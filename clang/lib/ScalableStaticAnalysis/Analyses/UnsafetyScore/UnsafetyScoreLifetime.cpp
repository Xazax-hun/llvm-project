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

/// Traverses the member initializers of \p FD, if a constructor, and its
/// body with \p V, as the CFG has them.
void traverseFunction(ConstDynamicRecursiveASTVisitor &V,
                      const FunctionDecl &FD) {
  if (const auto *Ctor = dyn_cast<CXXConstructorDecl>(&FD))
    for (const CXXCtorInitializer *Init : Ctor->inits())
      if (!V.TraverseStmt(Init->getInit()))
        return;
  V.TraverseStmt(FD.getBody());
}

/// Finds control flow in a function and its member initializers (not in the
/// lambdas and blocks in it, which are analyzed on their own) that the CFG
/// does not model: exceptions, indirect gotos, `asm goto`, functions that
/// return twice, coroutines.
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

/// Finds, in the body of a function and its member initializers (not in the
/// lambdas and blocks in it, which are analyzed on their own), what the
/// analysis could report something about: a temporary; a variable of
/// automatic storage (a parameter too) used other than by loading its value
/// or assigning to it (its address taken, a reference bound to it, a member
/// called on it, an array decaying, a capture by reference); or what the
/// analysis takes to invalidate a borrow: a `delete`, a call of a mutating
/// member of a standard container, of a destructor or `std::destroy_at`, or
/// of a function (or constructor) freeing memory (FactsGenerator); default
/// arguments included. Without any, nothing borrows storage that could end, so
/// nothing is reported.
class ReportableFinder : public ConstDynamicRecursiveASTVisitor {
public:
  bool Found = false;

  bool
  VisitMaterializeTemporaryExpr(const MaterializeTemporaryExpr *) override {
    return found();
  }
  // Visited before their operands.
  bool VisitImplicitCastExpr(const ImplicitCastExpr *ICE) override {
    if (ICE->getCastKind() == CK_LValueToRValue)
      ValueOnly.insert(ICE->getSubExpr()->IgnoreParens());
    return true;
  }
  bool VisitBinaryOperator(const BinaryOperator *BO) override {
    if (BO->isAssignmentOp())
      ValueOnly.insert(BO->getLHS()->IgnoreParens());
    return true;
  }
  bool VisitUnaryOperator(const UnaryOperator *UO) override {
    if (UO->isIncrementDecrementOp())
      ValueOnly.insert(UO->getSubExpr()->IgnoreParens());
    return true;
  }
  bool VisitDeclRefExpr(const DeclRefExpr *DRE) override {
    const auto *VD = dyn_cast<VarDecl>(DRE->getDecl());
    if (VD && VD->hasLocalStorage() && !ValueOnly.contains(DRE))
      return found();
    return true;
  }
  bool VisitCXXDeleteExpr(const CXXDeleteExpr *) override { return found(); }
  bool VisitCallExpr(const CallExpr *CE) override {
    const FunctionDecl *Callee = CE->getDirectCallee();
    if (!Callee)
      return true;
    const auto *MD = dyn_cast<CXXMethodDecl>(Callee);
    if ((MD && MD->isInstance() && isInvalidationMethod(*MD)) ||
        destructsFirstArg(*Callee) || isFreeingFunction(*Callee))
      return found();
    return true;
  }
  bool VisitCXXConstructExpr(const CXXConstructExpr *CE) override {
    return isFreeingFunction(*CE->getConstructor()) ? found() : true;
  }
  // Not traversed, but the analysis models what it materializes.
  bool VisitCXXDefaultArgExpr(const CXXDefaultArgExpr *DAE) override {
    return TraverseStmt(DAE->getExpr());
  }
  bool TraverseLambdaExpr(const LambdaExpr *LE) override {
    for (const LambdaCapture &C : LE->captures())
      if (C.capturesVariable() && C.getCaptureKind() == LCK_ByRef)
        return found();
    // What initializes the captures is evaluated here.
    for (const Expr *Init : LE->capture_inits())
      if (Init && !TraverseStmt(Init))
        return false;
    return true;
  }
  bool VisitBlockExpr(const BlockExpr *BE) override {
    for (const BlockDecl::Capture &C : BE->getBlockDecl()->captures())
      if (C.isByRef())
        return found();
    return true;
  }
  bool TraverseBlockDecl(const BlockDecl *) override { return true; }

private:
  bool found() {
    Found = true;
    return false;
  }

  /// The operands whose value only is used: loaded, or assigned to.
  llvm::DenseSet<const Expr *> ValueOnly;
};

/// Records what the analysis reports: the uses of dangling and invalidated
/// borrows, with what invalidated them, and (for the noescape query) the
/// parameters it reports escaping despite `noescape`.
class ReportRecorder final : public LifetimeSafetySemaHelper {
public:
  /// A use of a dangling or invalidated borrow: where, for an invalidation
  /// what invalidated it, and the expression used, if any. A use the
  /// analysis only suspects (Charged = false) is not charged, and not
  /// credited either.
  struct Use {
    SourceLocation Loc;
    const Expr *By = nullptr;
    const Expr *E = nullptr;
    bool Charged = true;
  };

  std::vector<Use> Uses;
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

  // A borrow of something moved from may be one of what it was moved into
  // (the warnings say it "could be a false positive"); and a local of `main`
  // stored into a global dangles only after `main` returns. Neither is
  // charged.
  void reportUseAfterScope(const Expr *, const UseSite &Use, const Expr *Moved,
                           SourceLocation,
                           llvm::ArrayRef<const Expr *>) override {
    Uses.push_back({Use.getLoc(), nullptr, Use.getExpr(), !Moved});
  }
  void reportUseAfterReturn(const Expr *, const Expr *Return, const Expr *Moved,
                            llvm::ArrayRef<const Expr *>) override {
    Uses.push_back({Return->getExprLoc(), nullptr, nullptr, !Moved});
  }
  void reportDanglingField(const Expr *Borrow, const FieldDecl *,
                           const Expr *Moved, bool, SourceLocation,
                           llvm::ArrayRef<const Expr *>) override {
    Uses.push_back({Borrow->getExprLoc(), nullptr, nullptr, !Moved});
  }
  void reportDanglingGlobal(const Expr *Borrow, const VarDecl *,
                            const Expr *Moved, SourceLocation,
                            llvm::ArrayRef<const Expr *>,
                            bool IsMain) override {
    Uses.push_back({Borrow->getExprLoc(), nullptr, nullptr, !Moved && !IsMain});
  }
  void reportUseAfterInvalidation(const Expr *, const UseSite &Use,
                                  const Expr *By,
                                  llvm::ArrayRef<const Expr *>) override {
    Uses.push_back({Use.getLoc(), By, Use.getExpr()});
  }
  void reportUseAfterInvalidation(const ParmVarDecl *, const UseSite &Use,
                                  const Expr *By,
                                  llvm::ArrayRef<const Expr *>) override {
    Uses.push_back({Use.getLoc(), By, Use.getExpr()});
  }
  void reportInvalidatedField(const Expr *, const FieldDecl *, const Expr *By,
                              llvm::ArrayRef<const Expr *>) override {
    Uses.push_back({By->getExprLoc(), By});
  }
  void reportInvalidatedField(const ParmVarDecl *, const FieldDecl *,
                              const Expr *By,
                              llvm::ArrayRef<const Expr *>) override {
    Uses.push_back({By->getExprLoc(), By});
  }
  void reportInvalidatedGlobal(const Expr *, const VarDecl *, const Expr *By,
                               llvm::ArrayRef<const Expr *>) override {
    Uses.push_back({By->getExprLoc(), By});
  }
  void reportInvalidatedGlobal(const ParmVarDecl *, const VarDecl *,
                               const Expr *By,
                               llvm::ArrayRef<const Expr *>) override {
    Uses.push_back({By->getExprLoc(), By});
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
    return holdsOnly(E, [&](const Loan &L) { return isBorrow(L, FD); });
  }

  /// \returns whether \p L borrows a `WTF::Borrow` of \p FD's own whose
  /// class implements CanBorrow.
  static bool isBorrow(const Loan &L, const FunctionDecl &FD) {
    const AccessPath &Path = L.getAccessPath();
    if (const auto *VD = dyn_cast_or_null<VarDecl>(Path.getAsValueDecl()))
      return isOwnAutomaticVariable(VD, FD) &&
             isCheckedBorrow(VD->getType().getNonReferenceType());
    const MaterializeTemporaryExpr *MTE = Path.getAsMaterializeTemporaryExpr();
    return MTE && isCheckedBorrow(MTE->getType());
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

/// Runs the analysis on \p FD with \p Opts, building the CFG as Sema does,
/// and calls \p Then with what it computed and reported, unless it does not
/// run (no CFG, or too large).
void runAnalysis(ASTContext &Ctx, const FunctionDecl &FD,
                 const LifetimeSafetyOpts &Opts,
                 llvm::function_ref<void(const CFG &, LifetimeSafetyAnalysis &,
                                         const ReportRecorder &)>
                     Then) {
  AnalysisDeclContext AC(/*ADCMgr=*/nullptr, &FD);
  setSemaCFGBuildOptions(AC.getCFGBuildOptions(),
                         Ctx.getLangOpts().EnableLifetimeSafetyTUAnalysis);
  if (!AC.getCFG())
    return;
  ReportRecorder Reports;
  LifetimeSafetyAnalysis Analysis(AC, &Reports, Opts);
  Analysis.run();
  // It skips functions with large CFGs.
  if (Analysis.hasRun())
    Then(*AC.getCFG(), Analysis, Reports);
}

} // namespace

bool LifetimeSafetyModel::canRun(const FunctionDecl &FD) const {
  const LangOptions &LangOpts = Ctx.getLangOpts();
  return !Ctx.getDiagnostics().hasUncompilableErrorOccurred() &&
         FD.doesThisDeclarationHaveABody() && !FD.isDependentContext() &&
         !FD.isDefaulted() && !FD.isImplicit() && !LangOpts.ObjC;
}

bool LifetimeSafetyModel::semaAnalyzes(const FunctionDecl &FD) const {
  const LangOptions &LangOpts = Ctx.getLangOpts();
  const DiagnosticsEngine &Diags = Ctx.getDiagnostics();
  // Keep in sync with the callers of IsLifetimeSafetyEnabled in
  // clang/lib/Sema/AnalysisBasedWarnings.cpp: Sema analyzes the functions
  // whose bodies it parses or instantiates without errors (the defaulted ones
  // it synthesizes only for their default member initializers), and, at the
  // end of the translation unit, those in the call graph. In C, unless
  // -fno-lifetime-safety-c (isLifetimeSafetyEnabled).
  if (!canRun(FD) || Diags.getIgnoreAllWarnings() ||
      Diags.getSuppressAllDiagnostics())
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
  if (!Inserted || !canRun(FD))
    return Result;
  // Nothing is credited where the CFG does not model the control flow. A
  // Borrow is checked at run time, whatever the warnings.
  bool Queries = !Sites.empty() || !Arguments.empty();
  bool Borrows = false;
  if (Queries) {
    UnmodeledFlowFinder Finder;
    traverseFunction(Finder, FD);
    Borrows = !Finder.Found;
  }
  bool Credits =
      Borrows && semaAnalyzes(FD) &&
      !Ctx.getDiagnostics().isIgnored(
          diag::warn_lifetime_safety_use_after_scope, FD.getBeginLoc());
  // Unless it may credit, the analysis only matters where it may report.
  if (!Credits) {
    ReportableFinder Finder;
    traverseFunction(Finder, FD);
    if (!Finder.Found)
      return Result;
  }
  auto Query = [&](const CFG &Cfg, LifetimeSafetyAnalysis &Analysis,
                   const ReportRecorder &Reports) {
    // Sema skips the functions larger than -lifetime-safety-max-cfg-blocks:
    // nothing checks them.
    unsigned SemaMax = Ctx.getLangOpts().LifetimeSafetyMaxCFGBlocks;
    if (SemaMax && Cfg.getNumBlockIDs() > SemaMax)
      Credits = false;
    bool Reported = false;
    // The uses reported, even trusted, are not credited.
    llvm::DenseSet<const Expr *> Used;
    // One obligation per use, however many borrows of it are reported.
    llvm::DenseMap<SourceLocation, size_t> At;
    for (const ReportRecorder::Use &U : Reports.Uses) {
      if (U.E)
        Used.insert(U.E->IgnoreParenImpCasts());
      if (!U.Charged)
        continue;
      const FunctionDecl *NoDelete =
          U.By ? getNoDeleteDeclaration(*U.By) : nullptr;
      Reported |= !NoDelete;
      // Only the invalidations say what invalidated the borrow.
      bool Invalidated = U.By;
      auto [It, New] = At.try_emplace(U.Loc, Result.Reports.size());
      if (New) {
        Result.Reports.push_back({U.Loc, NoDelete, Invalidated, U.E});
        continue;
      }
      LifetimeProofs::Report &R = Result.Reports[It->second];
      if (!NoDelete)
        R.NoDelete = nullptr;
      R.Invalidated &= Invalidated;
      if (R.Used != U.E)
        R.Used = nullptr;
    }
    if (!Borrows || Reported)
      return;
    // Most functions borrow no Borrow, and most are not credited.
    bool AnyBorrow = llvm::any_of(
        Analysis.getFactManager().getLoanMgr().getLoans(),
        [&](const Loan *L) { return LoanQuery::isBorrow(*L, FD); });
    if (!AnyBorrow && !Credits)
      return;
    auto IsUsed = [&](const Expr *E) {
      return Used.contains(E->IgnoreParenImpCasts());
    };
    LoanQuery Loans(FD, Cfg, Analysis);
    if (AnyBorrow) {
      for (auto [Site, Pointer] : Sites)
        if (!IsUsed(Site) && !IsUsed(Pointer) &&
            Loans.holdsOnlyBorrows(Pointer))
          Result.BorrowedDereferences.insert(Site);
      for (const Expr *Arg : Arguments)
        if (!IsUsed(Arg) && Loans.holdsOnlyBorrows(Arg))
          Result.BorrowedArguments.insert(Arg);
    }
    if (!Credits)
      return;
    Result.Vouches = true;
    for (auto [Site, Pointer] : Sites)
      if (!IsUsed(Site) && !IsUsed(Pointer) &&
          Loans.holdsOnlyLocalLoans(Pointer))
        Result.Dereferences.insert(Site);
    for (const Expr *Arg : Arguments)
      if (!IsUsed(Arg) && Loans.holdsOnlyLocalLoans(Arg))
        Result.Arguments.insert(Arg);
  };
  // The score's own options, not the warnings': it checks dangling and
  // invalidated borrows, not the uses of destructors at the end of a scope,
  // nor the escapes of fields or the annotations. Nor does it take
  // -lifetime-safety-max-cfg-blocks, which would drop charges: its own cap
  // bounds the cost on huge (often generated) functions.
  LifetimeSafetyOpts Opts;
  Opts.MaxCFGBlocks = LifetimeSafetyModel::MaxCFGBlocks;
  runAnalysis(Ctx, FD, Opts, Query);
  return Result;
}

std::optional<llvm::StringRef>
LifetimeSafetyModel::whyNoEscapeUntrusted(const FunctionDecl &FD,
                                          const ParmVarDecl &P) {
  const DiagnosticsEngine &Diags = Ctx.getDiagnostics();
  // Sema decides to check at the function, and warns at the parameter, where
  // a pragma may ignore the warning.
  if (!semaAnalyzes(FD) ||
      Diags.isIgnored(diag::warn_lifetime_safety_noescape_escapes,
                      FD.getBeginLoc()) ||
      Diags.isIgnored(diag::warn_lifetime_safety_noescape_escapes,
                      P.getBeginLoc()))
    return llvm::StringRef("disabled");
  auto [It, Inserted] = NoEscapeViolations.try_emplace(&FD);
  std::optional<llvm::DenseSet<const ParmVarDecl *>> &Violations = It->second;
  if (Inserted) {
    // Sema's cap on the size of the functions it analyzes; only the check
    // of noescape matters.
    LifetimeSafetyOpts Opts;
    Opts.MaxCFGBlocks = Ctx.getLangOpts().LifetimeSafetyMaxCFGBlocks;
    Opts.CheckNoescapeViolations = true;
    runAnalysis(Ctx, FD, Opts,
                [&](const CFG &, LifetimeSafetyAnalysis &,
                    const ReportRecorder &Reports) {
                  Violations = Reports.NoEscapeViolations;
                });
  }
  if (!Violations)
    return llvm::StringRef("not analyzed");
  if (Violations->contains(&P))
    return llvm::StringRef("fired");
  return std::nullopt;
}
