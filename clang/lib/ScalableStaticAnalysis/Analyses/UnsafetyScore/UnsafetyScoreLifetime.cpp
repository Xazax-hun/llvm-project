//===- UnsafetyScoreLifetime.cpp ------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The lifetime safety analysis tracks which loans (borrows of storage) each
// origin (a level of indirection of a pointer-like value) may hold at each
// point. The score asks it, where a dereference or a call evaluates a
// pointer, which loans the pointer holds (see LifetimeProofs).
//
//===----------------------------------------------------------------------===//

#include "UnsafetyScoreLifetime.h"
#include "UnsafetyScoreWebKit.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DynamicRecursiveASTVisitor.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/StmtCXX.h"
#include "clang/Analysis/Analyses/LifetimeSafety/Facts.h"
#include "clang/Analysis/Analyses/LifetimeSafety/LifetimeAnnotations.h"
#include "clang/Analysis/Analyses/LifetimeSafety/LifetimeSafety.h"
#include "clang/Analysis/Analyses/LifetimeSafety/LoanPropagation.h"
#include "clang/Analysis/Analyses/LifetimeSafety/Loans.h"
#include "clang/Analysis/Analyses/LifetimeSafety/Origins.h"
#include "clang/Analysis/AnalysisDeclContext.h"
#include "clang/Analysis/CFG.h"
#include "clang/Basic/Builtins.h"
#include "clang/Basic/DiagnosticSema.h"
#include "clang/Basic/SourceManager.h"
#include "llvm/ADT/SmallVector.h"
#include <optional>

using namespace clang;
using namespace ssaf;
using namespace clang::lifetimes;
using namespace clang::lifetimes::internal;

namespace {

/// \returns whether \p VD is an automatic variable of \p FD itself, not of a
/// lambda, block or function enclosing it. Parameters are included.
bool isOwnAutomaticVariable(const VarDecl *VD, const FunctionDecl &FD) {
  return VD->hasLocalStorage() && VD->getParentFunctionOrMethod() ==
                                      static_cast<const DeclContext *>(&FD);
}

/// Finds control flow in the body of a function (not of the lambdas and
/// blocks in it, which are analyzed on their own) that the CFG does not
/// model: exceptions, indirect gotos, `asm goto`, functions that return
/// twice, coroutines.
class UnmodeledFlowFinder : public ConstDynamicRecursiveASTVisitor {
public:
  bool Found = false;

  bool VisitCXXTryStmt(const CXXTryStmt *) override { return found(); }
  bool VisitSEHTryStmt(const SEHTryStmt *) override { return found(); }
  bool VisitIndirectGotoStmt(const IndirectGotoStmt *) override {
    return found();
  }
  bool VisitGCCAsmStmt(const GCCAsmStmt *S) override {
    return S->isAsmGoto() ? found() : true;
  }
  bool VisitCoroutineBodyStmt(const CoroutineBodyStmt *) override {
    return found();
  }
  bool VisitCallExpr(const CallExpr *CE) override {
    const FunctionDecl *Callee = CE->getDirectCallee();
    if (Callee && (Callee->hasAttr<ReturnsTwiceAttr>() ||
                   (Callee->getBuiltinID() &&
                    Callee->getASTContext().BuiltinInfo.isReturnsTwice(
                        Callee->getBuiltinID()))))
      return found();
    return true;
  }
  bool TraverseLambdaExpr(const LambdaExpr *) override { return true; }
  bool TraverseBlockDecl(const BlockDecl *) override { return true; }

private:
  bool found() {
    Found = true;
    return false;
  }
};

/// Records what the analysis reports: whether it reports any dangling
/// borrow, the uses of invalidated borrows, and the parameters it reports
/// escaping despite `noescape`.
class ReportRecorder final : public LifetimeSafetySemaHelper {
public:
  /// A use of an invalidated borrow: where, the use expression if any, and
  /// what invalidated it.
  struct Invalidation {
    SourceLocation Loc;
    const Expr *Use;
    const Expr *By;
  };

  bool Dangling = false;
  std::vector<Invalidation> Invalidations;
  llvm::DenseSet<const ParmVarDecl *> NoEscapeViolations;

  void reportNoescapeViolation(const ParmVarDecl *P, const Expr *) override {
    NoEscapeViolations.insert(P);
  }
  void reportNoescapeViolation(const ParmVarDecl *P,
                               const FieldDecl *) override {
    NoEscapeViolations.insert(P);
  }
  void reportNoescapeViolation(const ParmVarDecl *P, const VarDecl *) override {
    NoEscapeViolations.insert(P);
  }
  void reportNoescapeViolation(const ParmVarDecl *P,
                               const CXXMethodDecl *) override {
    NoEscapeViolations.insert(P);
  }

  void reportUseAfterScope(const Expr *, const UseSite &, const Expr *,
                           SourceLocation,
                           llvm::ArrayRef<const Expr *>) override {
    Dangling = true;
  }
  void reportUseAfterReturn(const Expr *, const Expr *, const Expr *,
                            llvm::ArrayRef<const Expr *>) override {
    Dangling = true;
  }
  void reportDanglingField(const Expr *, const FieldDecl *, const Expr *, bool,
                           SourceLocation,
                           llvm::ArrayRef<const Expr *>) override {
    Dangling = true;
  }
  void reportDanglingGlobal(const Expr *, const VarDecl *, const Expr *,
                            SourceLocation, llvm::ArrayRef<const Expr *>,
                            bool) override {
    Dangling = true;
  }
  void reportUseAfterInvalidation(const Expr *, const UseSite &Use,
                                  const Expr *By,
                                  llvm::ArrayRef<const Expr *>) override {
    Invalidations.push_back({Use.getLoc(), Use.getExpr(), By});
  }
  void reportUseAfterInvalidation(const ParmVarDecl *, const UseSite &Use,
                                  const Expr *By,
                                  llvm::ArrayRef<const Expr *>) override {
    Invalidations.push_back({Use.getLoc(), Use.getExpr(), By});
  }
  void reportInvalidatedField(const Expr *, const FieldDecl *, const Expr *By,
                              llvm::ArrayRef<const Expr *>) override {
    Invalidations.push_back({By->getExprLoc(), nullptr, By});
  }
  void reportInvalidatedField(const ParmVarDecl *, const FieldDecl *,
                              const Expr *By,
                              llvm::ArrayRef<const Expr *>) override {
    Invalidations.push_back({By->getExprLoc(), nullptr, By});
  }
  void reportInvalidatedGlobal(const Expr *, const VarDecl *, const Expr *By,
                               llvm::ArrayRef<const Expr *>) override {
    Invalidations.push_back({By->getExprLoc(), nullptr, By});
  }
  void reportInvalidatedGlobal(const ParmVarDecl *, const VarDecl *,
                               const Expr *By,
                               llvm::ArrayRef<const Expr *>) override {
    Invalidations.push_back({By->getExprLoc(), nullptr, By});
  }
};

/// Answers, for an expression of the function, which loans its value holds
/// where it is evaluated or used.
class LoanQuery {
public:
  LoanQuery(const FunctionDecl &FD, const CFG &Cfg,
            LifetimeSafetyAnalysis &Analysis)
      : FD(FD), FactMgr(Analysis.getFactManager()),
        Loans(Analysis.getLoanPropagation()), Origins(FactMgr.getOriginMgr()) {
    for (const Origin &O : Origins.getOrigins())
      if (const Expr *E = O.getExpr())
        ExprsWithOrigins.insert(E);
    for (const CFGBlock *B : Cfg)
      for (const Fact *F : FactMgr.getFacts(B)) {
        if (const auto *UF = F->getAs<UseFact>()) {
          if (const Expr *E = UF->getUseExpr())
            Uses[E->IgnoreParens()].push_back(F);
        } else if (const auto *IF = F->getAs<IssueFact>()) {
          Writers[IF->getOriginID()].push_back(F);
        } else if (const auto *OFF = F->getAs<OriginFlowFact>()) {
          Writers[OFF->getDestOriginID()].push_back(F);
        }
      }
  }

  /// \returns whether the value of \p E (the pointer or view a glvalue
  /// designates) holds a loan where it is evaluated or used, and only loans
  /// of storage the analysis models the end of (see LifetimeProofs).
  bool holdsOnlyLocalLoans(const Expr *E) {
    return holdsOnly(E, [&](const Loan &L) { return isLocal(L); });
  }

  /// \returns whether the value of \p E holds a loan where it is evaluated or
  /// used, and only loans of a `WTF::Borrow` of the function's own (a local
  /// variable or a temporary) whose class implements CanBorrow.
  bool holdsOnlyBorrows(const Expr *E) {
    return holdsOnly(E, [&](const Loan &L) {
      const AccessPath &Path = L.getAccessPath();
      if (const auto *VD = dyn_cast_or_null<VarDecl>(Path.getAsValueDecl()))
        return isOwnAutomaticVariable(VD, FD) &&
               isCheckedBorrow(VD->getType().getNonReferenceType());
      const MaterializeTemporaryExpr *MTE =
          Path.getAsMaterializeTemporaryExpr();
      return MTE && isCheckedBorrow(MTE->getType());
    });
  }

private:
  bool holdsOnly(const Expr *E, llvm::function_ref<bool(const Loan &)> Pred) {
    while (true) {
      E = E->IgnoreParens();
      if (const auto *EWC = dyn_cast<ExprWithCleanups>(E))
        E = EWC->getSubExpr();
      else if (const auto *OVE = dyn_cast<OpaqueValueExpr>(E);
               OVE && OVE->getSourceExpr())
        E = OVE->getSourceExpr();
      else
        break;
    }
    // Creating origins the analysis did not would add ones it knows nothing
    // about.
    if (!ExprsWithOrigins.contains(E))
      return false;
    OriginList *List = Origins.getOrCreateList(E);
    OriginList *Value = E->isGLValue() ? List->peelOuterOrigin() : List;
    if (!Value)
      return false;
    llvm::SmallVector<const Fact *, 4> Points;
    if (auto It = Uses.find(E); It != Uses.end())
      Points.append(It->second);
    if (auto It = Writers.find(List->getOuterOriginID()); It != Writers.end())
      Points.append(It->second);
    bool Any = false;
    for (const Fact *F : Points)
      for (LoanID LID : Loans.getLoans(Value->getOuterOriginID(), F)) {
        Any = true;
        if (!Pred(*FactMgr.getLoanMgr().getLoan(LID)))
          return false;
      }
    return Any && sourcesHoldLoans(Value->getOuterOriginID());
  }

  /// \returns whether \p L borrows storage the analysis models the end of:
  /// an automatic variable of the function (or a part of it, or what it
  /// owns), or a temporary; or storage that does not end, a variable of
  /// static storage or an element of one that is an array. Not what a static
  /// owner owns, which any call may change; nor what a parameter, a field or
  /// `this` refers to, nor what is allocated.
  bool isLocal(const Loan &L) const {
    const AccessPath &Path = L.getAccessPath();
    if (const auto *VD = dyn_cast_or_null<VarDecl>(Path.getAsValueDecl())) {
      if (!VD->hasGlobalStorage())
        return isOwnAutomaticVariable(VD, FD);
      // What a method of an owner returns borrows the owner itself
      // (`&gv[0]`, `gs.c_str()`), so a static owner is not taken to be
      // storage that does not end, even when its own address is borrowed.
      QualType T = VD->getType();
      for (const PathElement &E : Path.getElements()) {
        if (E.isField()) {
          T = E.getFieldDecl()->getType();
        } else if (const ArrayType *AT = T->getAsArrayTypeUnsafe()) {
          T = AT->getElementType();
        } else {
          return false;
        }
      }
      return !isGslOwnerType(T);
    }
    return Path.getAsMaterializeTemporaryExpr();
  }

  /// \returns whether every value that flows into \p Start, directly or
  /// through other origins, holds a loan where it flows (or is a null
  /// pointer constant): a value the analysis does not model holds none, and
  /// the loans the use sees say nothing about it.
  bool sourcesHoldLoans(OriginID Start) const {
    llvm::SmallVector<OriginID, 8> Work = {Start};
    llvm::DenseSet<OriginID> Visited = {Start};
    while (!Work.empty()) {
      auto It = Writers.find(Work.pop_back_val());
      if (It == Writers.end())
        continue;
      for (const Fact *F : It->second) {
        const auto *Flow = F->getAs<OriginFlowFact>();
        if (!Flow)
          continue;
        OriginID Src = Flow->getSrcOriginID();
        const Expr *SrcExpr = Origins.getOrigin(Src).getExpr();
        if (Loans.getLoans(Src, F).isEmpty() &&
            !(SrcExpr &&
              SrcExpr->isNullPointerConstant(
                  FD.getASTContext(), Expr::NPC_ValueDependentIsNotNull)))
          return false;
        if (Visited.insert(Src).second)
          Work.push_back(Src);
      }
    }
    return true;
  }

  const FunctionDecl &FD;
  FactManager &FactMgr;
  const LoanPropagationAnalysis &Loans;
  OriginManager &Origins;
  llvm::DenseSet<const Expr *> ExprsWithOrigins;
  llvm::DenseMap<const Expr *, llvm::SmallVector<const Fact *, 1>> Uses;
  llvm::DenseMap<OriginID, llvm::SmallVector<const Fact *, 1>> Writers;
};

/// Sets the CFG build options Sema uses for the analysis.
void setSemaCFGBuildOptions(CFG::BuildOptions &Options, bool TUMode) {
  if (!TUMode) {
    // Keep in sync with AnalysisBasedWarnings::IssueWarnings in
    // clang/lib/Sema/AnalysisBasedWarnings.cpp, which builds one CFG for all
    // of its analyses with these options, and adds those the lifetime safety
    // analysis needs.
    Options.PruneTriviallyFalseEdges = true;
    Options.AddEHEdges = false;
    Options.AddInitializers = true;
    Options.AddImplicitDtors = true;
    Options.AddParameterLifetimes = true;
    Options.AddTemporaryDtors = true;
    Options.AddCXXNewAllocator = false;
    Options.AddCXXDefaultInitExprInCtors = true;
  }
  setLifetimeSafetyCFGBuildOptions(Options);
}

/// Runs the analysis on \p FD as Sema does, and calls \p Then with what it
/// computed and reported, unless it does not run (no CFG, or too large).
void runAnalysis(ASTContext &Ctx, const FunctionDecl &FD,
                 llvm::function_ref<void(const CFG &, LifetimeSafetyAnalysis &,
                                         const ReportRecorder &)>
                     Then) {
  const LangOptions &LangOpts = Ctx.getLangOpts();
  AnalysisDeclContext AC(/*ADCMgr=*/nullptr, &FD);
  setSemaCFGBuildOptions(AC.getCFGBuildOptions(),
                         LangOpts.EnableLifetimeSafetyTUAnalysis);
  if (!AC.getCFG())
    return;
  ReportRecorder Reports;
  LifetimeSafetyAnalysis Analysis(
      AC, &Reports, getLifetimeSafetyOpts(Ctx.getDiagnostics(), LangOpts, &FD));
  Analysis.run();
  // It skips functions with large CFGs.
  if (Analysis.hasRun())
    Then(*AC.getCFG(), Analysis, Reports);
}

} // namespace

bool LifetimeSafetyModel::semaAnalyzes(const FunctionDecl &FD) const {
  const LangOptions &LangOpts = Ctx.getLangOpts();
  const DiagnosticsEngine &Diags = Ctx.getDiagnostics();
  // Keep in sync with the callers of IsLifetimeSafetyEnabled in
  // clang/lib/Sema/AnalysisBasedWarnings.cpp: Sema analyzes the functions
  // whose bodies it parses or instantiates without errors (the defaulted ones
  // it synthesizes only for their default member initializers), and, at the
  // end of the translation unit, those in the call graph.
  if (Diags.hasUncompilableErrorOccurred() || Diags.getIgnoreAllWarnings() ||
      Diags.getSuppressAllDiagnostics())
    return false;
  if (!FD.doesThisDeclarationHaveABody() || FD.isDependentContext() ||
      FD.isDefaulted() || FD.isImplicit())
    return false;
  if (LangOpts.EnableLifetimeSafetyTUAnalysis) {
    const IdentifierInfo *II = FD.getIdentifier();
    return isLifetimeSafetyEnabled(Diags, LangOpts,
                                   Ctx.getTranslationUnitDecl()) &&
           (!II || !II->getName().starts_with("__inline"));
  }
  // Sema's notion of a system header, not the score's (UnsafetyScoreSystem.h):
  // what Sema does not analyze is proven nothing.
  if (Diags.getSuppressSystemWarnings() &&
      Ctx.getSourceManager().isInSystemHeader(FD.getLocation()))
    return false;
  return isLifetimeSafetyEnabled(Diags, LangOpts, &FD);
}

const LifetimeProofs &
LifetimeSafetyModel::findProven(const FunctionDecl &FD,
                                const DereferenceSites &Sites,
                                llvm::ArrayRef<const Expr *> Arguments) {
  auto [It, Inserted] = Proven.try_emplace(&FD);
  LifetimeProofs &Result = It->second;
  if (!Inserted || !semaAnalyzes(FD))
    return Result;
  // The invalidations it reports are charged whatever else holds.
  bool Credits = !Ctx.getDiagnostics().isIgnored(
      diag::warn_lifetime_safety_use_after_scope, FD.getBeginLoc());
  if (Credits) {
    UnmodeledFlowFinder Finder;
    Finder.TraverseStmt(FD.getBody());
    Credits = !Finder.Found;
  }
  auto Query = [&](const CFG &Cfg, LifetimeSafetyAnalysis &Analysis,
                   const ReportRecorder &Reports) {
    // What the run says about `noescape` is kept for whyNoEscapeUntrusted.
    NoEscapeViolations[&FD] = Reports.NoEscapeViolations;
    std::optional<LoanQuery> Lazy;
    auto Loans = [&]() -> LoanQuery & {
      if (!Lazy)
        Lazy.emplace(FD, Cfg, Analysis);
      return *Lazy;
    };
    // What a Borrow keeps valid cannot be invalidated: a report of an
    // invalidation does not withdraw its credit.
    bool Borrows = Credits && !Reports.Dangling;
    for (const ReportRecorder::Invalidation &I : Reports.Invalidations)
      Result.Invalidations.push_back(
          {I.Loc, I.By, Borrows && I.Use && Loans().holdsOnlyBorrows(I.Use)});
    if (!Borrows || (Sites.empty() && Arguments.empty()))
      return;
    for (auto [Site, Pointer] : Sites)
      if (Loans().holdsOnlyBorrows(Pointer))
        Result.BorrowedDereferences.insert(Site);
    for (const Expr *Arg : Arguments)
      if (Loans().holdsOnlyBorrows(Arg))
        Result.BorrowedArguments.insert(Arg);
    if (!Reports.Invalidations.empty())
      return;
    Result.Vouches = true;
    for (auto [Site, Pointer] : Sites)
      if (Loans().holdsOnlyLocalLoans(Pointer))
        Result.Dereferences.insert(Site);
    for (const Expr *Arg : Arguments)
      if (Loans().holdsOnlyLocalLoans(Arg))
        Result.Arguments.insert(Arg);
  };
  runAnalysis(Ctx, FD, Query);
  return Result;
}

std::optional<llvm::StringRef>
LifetimeSafetyModel::whyNoEscapeUntrusted(const FunctionDecl &FD,
                                          const ParmVarDecl &P) {
  const DiagnosticsEngine &Diags = Ctx.getDiagnostics();
  // Sema decides to check at the function (getLifetimeSafetyOpts), and warns
  // at the parameter, where a pragma may ignore the warning.
  if (!semaAnalyzes(FD) ||
      Diags.isIgnored(diag::warn_lifetime_safety_noescape_escapes,
                      FD.getBeginLoc()) ||
      Diags.isIgnored(diag::warn_lifetime_safety_noescape_escapes,
                      P.getBeginLoc()))
    return llvm::StringRef("disabled");
  auto [It, Inserted] = NoEscapeViolations.try_emplace(&FD);
  if (Inserted)
    runAnalysis(Ctx, FD,
                [&](const CFG &, LifetimeSafetyAnalysis &,
                    const ReportRecorder &Reports) {
                  It->second = Reports.NoEscapeViolations;
                });
  if (!It->second)
    return llvm::StringRef("not analyzed");
  if (It->second->contains(&P))
    return llvm::StringRef("fired");
  return std::nullopt;
}
