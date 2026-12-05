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

/// Records what the analysis reports: whether it reports any dangling or
/// invalidated borrow; the parameters it reports escaping despite
/// `noescape`; what it reports about `lifetimebound`.
class ReportRecorder final : public LifetimeSafetySemaHelper {
public:
  bool Dangling = false;
  llvm::DenseSet<const ParmVarDecl *> NoEscapeViolations;
  llvm::DenseSet<const Decl *> LifetimeBoundViolations;
  /// Whether it suggests `lifetimebound` for something returned, or reports
  /// the address of local storage returned.
  bool ReturnsUnannotated = false;

  void reportLifetimeboundViolation(const ParmVarDecl *P) override {
    LifetimeBoundViolations.insert(P);
  }
  void reportLifetimeboundViolation(const CXXMethodDecl *MD) override {
    LifetimeBoundViolations.insert(MD);
  }
  void suggestLifetimeboundToParmVar(WarningScope, const ParmVarDecl *,
                                     EscapingTarget Target) override {
    if (isa<const Expr *>(Target))
      ReturnsUnannotated = true;
  }
  void suggestLifetimeboundToImplicitThis(WarningScope, const CXXMethodDecl *,
                                          const Expr *) override {
    ReturnsUnannotated = true;
  }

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
    ReturnsUnannotated = true;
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
  void reportUseAfterInvalidation(const Expr *, const UseSite &, const Expr *,
                                  llvm::ArrayRef<const Expr *>) override {
    Dangling = true;
  }
  void reportUseAfterInvalidation(const ParmVarDecl *, const UseSite &,
                                  const Expr *,
                                  llvm::ArrayRef<const Expr *>) override {
    Dangling = true;
  }
  void reportInvalidatedField(const Expr *, const FieldDecl *, const Expr *,
                              llvm::ArrayRef<const Expr *>) override {
    Dangling = true;
  }
  void reportInvalidatedField(const ParmVarDecl *, const FieldDecl *,
                              const Expr *,
                              llvm::ArrayRef<const Expr *>) override {
    Dangling = true;
  }
  void reportInvalidatedGlobal(const Expr *, const VarDecl *, const Expr *,
                               llvm::ArrayRef<const Expr *>) override {
    Dangling = true;
  }
  void reportInvalidatedGlobal(const ParmVarDecl *, const VarDecl *,
                               const Expr *,
                               llvm::ArrayRef<const Expr *>) override {
    Dangling = true;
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
        if (!isLocal(*FactMgr.getLoanMgr().getLoan(LID)))
          return false;
      }
    return Any && sourcesHoldLoans(Value->getOuterOriginID());
  }

private:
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
  if (!Inserted || (Sites.empty() && Arguments.empty()) || !semaAnalyzes(FD) ||
      Ctx.getDiagnostics().isIgnored(diag::warn_lifetime_safety_use_after_scope,
                                     FD.getBeginLoc()))
    return Result;
  UnmodeledFlowFinder Finder;
  Finder.TraverseStmt(FD.getBody());
  if (Finder.Found)
    return Result;
  auto Query = [&](const CFG &Cfg, LifetimeSafetyAnalysis &Analysis,
                   const ReportRecorder &Reports) {
    // What the run says about annotations is kept for checkNoEscape and
    // checkLifetimeBound.
    Annotations[&FD] = AnnotationReports{Reports.NoEscapeViolations,
                                         Reports.LifetimeBoundViolations,
                                         Reports.ReturnsUnannotated};
    if (Reports.Dangling)
      return;
    Result.Vouches = true;
    LoanQuery Loans(FD, Cfg, Analysis);
    for (auto [Site, Pointer] : Sites)
      if (Loans.holdsOnlyLocalLoans(Pointer))
        Result.Dereferences.insert(Site);
    for (const Expr *Arg : Arguments)
      if (Loans.holdsOnlyLocalLoans(Arg))
        Result.Arguments.insert(Arg);
  };
  runAnalysis(Ctx, FD, Query);
  return Result;
}

const std::optional<LifetimeSafetyModel::AnnotationReports> &
LifetimeSafetyModel::getAnnotationReports(const FunctionDecl &FD) {
  auto [It, Inserted] = Annotations.try_emplace(&FD);
  std::optional<AnnotationReports> &Reported = It->second;
  if (!Inserted)
    return Reported;
  auto Record = [&](const CFG &, LifetimeSafetyAnalysis &,
                    const ReportRecorder &Reports) {
    Reported = AnnotationReports{Reports.NoEscapeViolations,
                                 Reports.LifetimeBoundViolations,
                                 Reports.ReturnsUnannotated};
  };
  runAnalysis(Ctx, FD, Record);
  return Reported;
}

AnnotationCheck LifetimeSafetyModel::checkNoEscape(const FunctionDecl &FD,
                                                   const ParmVarDecl &P) {
  const DiagnosticsEngine &Diags = Ctx.getDiagnostics();
  // Sema decides to check at the function (getLifetimeSafetyOpts), and warns
  // at the parameter, where a pragma may ignore the warning.
  if (!semaAnalyzes(FD) ||
      Diags.isIgnored(diag::warn_lifetime_safety_noescape_escapes,
                      FD.getBeginLoc()) ||
      Diags.isIgnored(diag::warn_lifetime_safety_noescape_escapes,
                      P.getBeginLoc()))
    return AnnotationCheck::Disabled;
  const std::optional<AnnotationReports> &Reported = getAnnotationReports(FD);
  if (!Reported)
    return AnnotationCheck::NotAnalyzed;
  return Reported->NoEscapeViolations.contains(&P) ? AnnotationCheck::Fired
                                                   : AnnotationCheck::Checked;
}

AnnotationCheck LifetimeSafetyModel::checkLifetimeBound(
    const FunctionDecl &FD, const Decl &Annotated, SourceLocation AttrLoc) {
  const DiagnosticsEngine &Diags = Ctx.getDiagnostics();
  SourceLocation At = FD.getBeginLoc();
  // Sema decides to check at the function (getLifetimeSafetyOpts); it warns
  // about the annotation where it is written, about what is returned
  // unannotated at the declarations to annotate, and about local storage
  // returned at the return.
  llvm::SmallVector<unsigned, 6> Checks = {
      diag::warn_lifetime_safety_lifetimebound_violation,
      diag::warn_lifetime_safety_intra_tu_param_suggestion,
      diag::warn_lifetime_safety_cross_tu_param_suggestion,
      diag::warn_lifetime_safety_return_stack_addr};
  if (const auto *MD = dyn_cast<CXXMethodDecl>(&FD); MD && MD->isInstance())
    Checks.append({diag::warn_lifetime_safety_intra_tu_this_suggestion,
                   diag::warn_lifetime_safety_cross_tu_this_suggestion});
  if (!semaAnalyzes(FD) ||
      llvm::any_of(Checks,
                   [&](unsigned ID) { return Diags.isIgnored(ID, At); }) ||
      (AttrLoc.isValid() &&
       Diags.isIgnored(diag::warn_lifetime_safety_lifetimebound_violation,
                       AttrLoc)))
    return AnnotationCheck::Disabled;
  const std::optional<AnnotationReports> &Reported = getAnnotationReports(FD);
  if (!Reported)
    return AnnotationCheck::NotAnalyzed;
  return Reported->LifetimeBoundViolations.contains(&Annotated) ||
                 Reported->ReturnsUnannotated
             ? AnnotationCheck::Fired
             : AnnotationCheck::Checked;
}
