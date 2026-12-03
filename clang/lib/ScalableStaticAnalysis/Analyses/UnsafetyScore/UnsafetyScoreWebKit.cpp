//===- UnsafetyScoreWebKit.cpp --------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Reuses the rules of the WebKit checkers (clangStaticAnalyzerWebKitSupport)
// to tell why they would accept a pointer, and decides whether that keeps the
// object alive.
//
//===----------------------------------------------------------------------===//

#include "UnsafetyScoreWebKit.h"
#include "UnsafetyScoreParameters.h"
#include "UnsafetyScoreSystem.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DynamicRecursiveASTVisitor.h"
#include "clang/AST/ExprCXX.h"
#include "clang/Basic/SourceManager.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "clang/StaticAnalyzer/Checkers/WebKit/ASTUtils.h"
#include "clang/StaticAnalyzer/Checkers/WebKit/PtrTypesSemantics.h"
#include "clang/StaticAnalyzer/Checkers/WebKit/RawPtrRefCheckerRules.h"
#include "clang/StaticAnalyzer/Checkers/WebKit/RawPtrRefSafetyModel.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallVector.h"
#include <optional>

using namespace clang;
using namespace ssaf;

namespace {

/// One policy of RawPtrRefSafetyModel and the mechanism standing for its
/// checkers.
struct Family {
  Mechanism By;
  std::unique_ptr<PtrRefSafetyModel> Model;
};

/// Locations a verdict relies on.
using Locations = llvm::SmallVector<SourceLocation, 4>;

/// What tracing the origins of a pointer found.
struct Trace {
  /// Every origin is one the checker accepts.
  bool Accepted = true;
  /// Every accepted origin keeps the object alive.
  bool Sound = true;
};

/// How a variable is used in the function declaring it.
struct VarUses {
  /// It is only loaded, and assigned by a plain assignment to its name whose
  /// result is only loaded or discarded.
  bool OnlyLoadedOrAssigned = true;
  /// Nothing may reach it but its name: no non-const reference is bound to
  /// it, its address is not taken, no lambda or block refers to it. Calling
  /// a member function on it (unless it returns a reference or pointer to
  /// it that is used) or copying it does not make it reachable.
  bool ReachableByNameOnly = true;
  /// The plain assignments to it.
  llvm::SmallVector<const BinaryOperator *, 2> Stores;
};

using FunctionUses = llvm::DenseMap<const VarDecl *, VarUses>;

class UseScanner : public ConstDynamicRecursiveASTVisitor {
public:
  explicit UseScanner(FunctionUses &Out) : Out(Out) {
    ShouldVisitTemplateInstantiations = true;
    ShouldVisitImplicitCode = true;
  }

  // Parents are visited before their children.
  bool VisitStmt(const Stmt *S) override {
    noteUnaliasedResults(S, Unaliased);
    return true;
  }

  bool VisitCastExpr(const CastExpr *CE) override {
    if (CE->getCastKind() == CK_LValueToRValue)
      if (const auto *DRE =
              dyn_cast<DeclRefExpr>(CE->getSubExpr()->IgnoreParens()))
        Loaded.insert(DRE);
    return true;
  }

  bool VisitBinaryOperator(const BinaryOperator *BO) override {
    const auto *DRE = dyn_cast<DeclRefExpr>(BO->getLHS());
    const auto *V = DRE ? dyn_cast<VarDecl>(DRE->getDecl()) : nullptr;
    // `T *&r = (p = q);` makes `p` reachable through `r`.
    if (BO->getOpcode() == BO_Assign && V &&
        (!BO->isGLValue() || Unaliased.contains(BO))) {
      Loaded.insert(DRE);
      Out[V].Stores.push_back(BO);
    }
    return true;
  }

  bool VisitCXXMemberCallExpr(const CXXMemberCallExpr *Call) override {
    if (!mayReturnObject(Call, Call->getMethodDecl()))
      byName(Call->getImplicitObjectArgument());
    return true;
  }

  bool VisitCallExpr(const CallExpr *Call) override {
    const FunctionDecl *Callee = Call->getDirectCallee();
    if (!Callee)
      return true;
    llvm::ArrayRef<const Expr *> Args(Call->getArgs(), Call->getNumArgs());
    // The object of an operator that is a member function is its first
    // argument; a static operator does not take it, and an explicit object
    // parameter is a parameter.
    if (const auto *MD = dyn_cast<CXXMethodDecl>(Callee);
        MD && isa<CXXOperatorCallExpr>(Call) && !Args.empty()) {
      if (MD->isImplicitObjectMemberFunction()) {
        if (!mayReturnObject(Call, MD))
          byName(Args.front());
        Args = Args.drop_front();
      } else if (MD->isStatic()) {
        Args = Args.drop_front();
      }
    }
    arguments(Callee, Args);
    return true;
  }

  bool VisitCXXConstructExpr(const CXXConstructExpr *E) override {
    arguments(E->getConstructor(),
              llvm::ArrayRef(E->getArgs(), E->getNumArgs()));
    return true;
  }

  bool VisitDeclRefExpr(const DeclRefExpr *DRE) override {
    const auto *V = dyn_cast<VarDecl>(DRE->getDecl());
    if (!V)
      return true;
    VarUses &U = Out[V];
    // A lambda or a block (capturing by reference, or by copy, which is
    // treated alike) may run whenever it is called.
    if (!Loaded.contains(DRE) || DRE->refersToEnclosingVariableOrCapture())
      U.OnlyLoadedOrAssigned = false;
    if (!ByName.contains(DRE) || DRE->refersToEnclosingVariableOrCapture())
      U.ReachableByNameOnly = false;
    return true;
  }

private:
  /// \returns whether the result of \p Call, a call of the method \p MD on
  /// an object, may designate the object afterwards: \p MD returns a
  /// non-const reference (or pointer) to an object of its class (or of a
  /// base), as an assignment operator does, and the result is used other
  /// than by loading it.
  bool mayReturnObject(const CallExpr *Call, const CXXMethodDecl *MD) const {
    if (!MD)
      return false;
    QualType T = MD->getReturnType();
    if (!T->isReferenceType() && !T->isPointerType())
      return false;
    QualType Pointee = T->getPointeeType();
    const CXXRecordDecl *R = Pointee->getAsCXXRecordDecl();
    const CXXRecordDecl *Class = MD->getParent();
    if (Pointee.isConstQualified() || !R ||
        !(declaresSameEntity(R, Class) ||
          (Class->hasDefinition() && Class->isDerivedFrom(R))))
      return false;
    return !Unaliased.contains(Call);
  }

  void byName(const Expr *E) {
    if (const auto *DRE = dyn_cast<DeclRefExpr>(E->IgnoreParenImpCasts()))
      ByName.insert(DRE);
  }

  /// Arguments bound to a parameter by value or by const reference.
  void arguments(const FunctionDecl *Callee,
                 llvm::ArrayRef<const Expr *> Args) {
    if (!Callee)
      return;
    unsigned N = std::min<size_t>(Callee->getNumParams(), Args.size());
    for (unsigned I = 0; I < N; ++I) {
      QualType T = Callee->getParamDecl(I)->getType();
      if (!T->isReferenceType() || T.getNonReferenceType().isConstQualified())
        byName(Args[I]);
    }
  }

  FunctionUses &Out;
  llvm::DenseSet<const DeclRefExpr *> Loaded;
  llvm::DenseSet<const DeclRefExpr *> ByName;
  llvm::DenseSet<const Expr *> Unaliased;
};

using SourceRangePair = std::pair<SourceLocation, SourceLocation>;

/// The source ranges of `[[clang::suppress]]` as the analyzer's
/// BugSuppression honors them (declarations and statements with the attribute
/// without arguments), as expansion locations: by file, and those spanning
/// files (an `#include` in a suppressed declaration) apart.
struct SuppressionRanges {
  llvm::DenseMap<FileID, llvm::SmallVector<SourceRangePair, 2>> ByFile;
  llvm::SmallVector<SourceRangePair, 2> AcrossFiles;
};

class SuppressionScanner : public ConstDynamicRecursiveASTVisitor {
public:
  SuppressionScanner(const SourceManager &SM, const SystemRoots &Roots,
                     SuppressionRanges &Out)
      : SM(SM), Roots(Roots), Out(Out) {
    ShouldVisitTemplateInstantiations = true;
    ShouldWalkTypesOfTypeLocs = false;
  }

  // Nothing is scored in system code.
  bool TraverseDecl(const Decl *D) override {
    if (D && !isa<TranslationUnitDecl>(D) && Roots.isSystem(D))
      return true;
    return ConstDynamicRecursiveASTVisitor::TraverseDecl(D);
  }

  bool VisitDecl(const Decl *D) override {
    if (llvm::any_of(D->specific_attrs<SuppressAttr>(), isAnalyzerSuppression))
      add(D->getSourceRange());
    return true;
  }

  bool VisitAttributedStmt(const AttributedStmt *S) override {
    for (const Attr *A : S->getAttrs())
      if (const auto *Suppress = dyn_cast<SuppressAttr>(A);
          Suppress && isAnalyzerSuppression(Suppress))
        add(S->getSubStmt()->getSourceRange());
    return true;
  }

private:
  static bool isAnalyzerSuppression(const SuppressAttr *A) {
    return !A->isGSL() && A->diagnosticIdentifiers().empty();
  }

  void add(SourceRange R) {
    if (R.isInvalid())
      return;
    SourceLocation Begin = SM.getExpansionLoc(R.getBegin());
    SourceLocation End = SM.getExpansionRange(R.getEnd()).getEnd();
    FileID File = SM.getFileID(Begin);
    if (SM.getFileID(End) == File)
      Out.ByFile[File].push_back({Begin, End});
    else
      Out.AcrossFiles.push_back({Begin, End});
  }

  const SourceManager &SM;
  const SystemRoots &Roots;
  SuppressionRanges &Out;
};

/// Finds the path from \p Root down to \p Target, \p Root first.
bool findPath(const Stmt *Root, const Stmt *Target,
              llvm::SmallVectorImpl<const Stmt *> &Path) {
  Path.push_back(Root);
  if (Root == Target)
    return true;
  for (const Stmt *Child : Root->children())
    if (Child && findPath(Child, Target, Path))
      return true;
  Path.pop_back();
  return false;
}

} // namespace

class SaferCppModel::Impl {
public:
  Impl(ASTContext &Ctx, const SystemRoots &Roots)
      : SM(Ctx.getSourceManager()), Ctx(Ctx), Roots(Roots) {
    Families.push_back({Mechanism::WebKitRefCounted, makeRefPtrSafetyModel()});
    Families.push_back({Mechanism::WebKitChecked, makeCheckedPtrSafetyModel()});
  }

  void decide(const FunctionDecl &FD, const Dereference &D, Obligation &O) {
    // `p[i]` accesses another object than the one `p` points to, which is
    // all the checkers vouch for.
    if (isa<ArraySubscriptExpr>(D.Site))
      return;
    llvm::SmallVector<const Family *, 2> Applicable;
    for (const Family &F : Families)
      if (F.Model->isUnsafePtr(D.Pointer->getType()).value_or(false))
        Applicable.push_back(&F);
    if (Applicable.empty() || !visitedByCheckers(FD))
      return;
    FileID File = fileOf(D.Site->getBeginLoc());
    const auto *MemberCall = dyn_cast_or_null<CXXMemberCallExpr>(D.Call);
    for (const Family *F : Applicable) {
      Locations Relied{D.Site->getBeginLoc()};
      bool Holds;
      if (QualType ThisType;
          MemberCall && callArgsChecksThis(MemberCall, *F, ThisType)) {
        // The checker reports the object of the call unless it accepts it.
        const Expr *Object = MemberCall->getImplicitObjectArgument();
        Relied.push_back(Object->getBeginLoc());
        Locations Accepted;
        Context C{FD, D, *F, Accepted, /*ObjectOfCheckedCall=*/true};
        Trace T = traceArgument(Object, ThisType, C);
        Holds = !T.Accepted || T.Sound;
        if (T.Accepted)
          Relied.append(Accepted);
      } else {
        Context C{FD, D, *F, Relied, /*ObjectOfCheckedCall=*/false};
        Trace T = traceArgument(D.Pointer, D.Pointer->getType(), C);
        Holds = T.Accepted && T.Sound;
      }
      // A report excluding the files with known violations must only need
      // the file of the obligation.
      if (!Holds || llvm::any_of(Relied, [&](SourceLocation L) {
            return fileOf(L) != File;
          }))
        continue;
      bool Suppressed = llvm::any_of(
          Relied, [&](SourceLocation L) { return isSuppressed(L); });
      O.addConditional(F->By, Suppressed);
    }
  }

  void decideArgument(const FunctionDecl &FD, const Expr *Call, const Expr *Arg,
                      QualType ParamType, const Expr *FullExpression,
                      CallArgument &A) {
    // The checker checks the default argument where it is written, in the
    // declaration of the callee.
    if (isa<CXXDefaultArgExpr>(Arg))
      return;
    llvm::SmallVector<const Family *, 2> Applicable;
    for (const Family &F : Families)
      if (F.Model->isUnsafePtr(ParamType).value_or(false))
        Applicable.push_back(&F);
    if (Applicable.empty() || !visitedByCheckers(FD))
      return;
    const FunctionDecl *Callee = nullptr;
    if (const auto *CE = dyn_cast<CallExpr>(Call)) {
      // The checker does not look at some indirect calls at all.
      if (!callArgsCheckerVisitsCall(CE))
        return;
      Callee = CE->getDirectCallee();
    } else {
      Callee = cast<CXXConstructExpr>(Call)->getConstructor();
    }
    FileID File = fileOf(Call->getExprLoc());
    Dereference D{Arg, Arg, FullExpression, Call};
    for (const Family *F : Applicable) {
      if (shouldSkipCallArgs(Call, argumentsOf(Call).size(), Callee, *F->Model,
                             TFA, SM))
        continue;
      Locations Relied{Arg->getBeginLoc()};
      Locations Accepted;
      // The callee runs while the object must be alive, as for the object of
      // a member call.
      Context C{FD, D, *F, Accepted, /*ObjectOfCheckedCall=*/true};
      Trace T = traceArgument(Arg, ParamType, C);
      // The checker reports the argument unless it accepts it.
      if (T.Accepted && !T.Sound)
        continue;
      if (T.Accepted)
        Relied.append(Accepted);
      if (llvm::any_of(Relied,
                       [&](SourceLocation L) { return fileOf(L) != File; }))
        continue;
      bool Suppressed = llvm::any_of(
          Relied, [&](SourceLocation L) { return isSuppressed(L); });
      A.addConditional(F->By, Suppressed);
    }
  }

private:
  static llvm::ArrayRef<const Expr *> argumentsOf(const Expr *Call) {
    if (const auto *CE = dyn_cast<CallExpr>(Call))
      return {CE->getArgs(), CE->getNumArgs()};
    const auto *Construct = cast<CXXConstructExpr>(Call);
    return {Construct->getArgs(), Construct->getNumArgs()};
  }

  /// What a trace is about.
  struct Context {
    const FunctionDecl &FD;
    const Dereference &D;
    const Family &F;
    Locations &Relied;
    /// The dereference is the object of a call the CallArgs checker checks,
    /// or the pointer is an argument of one, so a non-trivial callee runs
    /// while the object must be alive.
    bool ObjectOfCheckedCall;
  };

  FileID fileOf(SourceLocation L) const {
    return SM.getFileID(SM.getExpansionLoc(L));
  }

  /// \returns whether the WebKit checkers visit the body of \p FD. They
  /// skip template patterns (checking instantiations instead) and the
  /// classes implementing smart pointers.
  bool visitedByCheckers(const FunctionDecl &FD) const {
    if (FD.isTemplated())
      return false;
    for (const DeclContext *DC = FD.getDeclContext(); DC; DC = DC->getParent())
      if (const auto *RD = dyn_cast<CXXRecordDecl>(DC);
          RD && isSmartPtrClass(safeGetName(RD)))
        return false;
    return true;
  }

  /// \returns whether RawPtrRefCallArgsChecker checks the object of \p Call
  /// for \p F, setting \p ThisType to the type it checks it as.
  bool callArgsChecksThis(const CXXMemberCallExpr *Call, const Family &F,
                          QualType &ThisType) {
    if (!callArgsCheckerVisitsCall(Call) ||
        isRefCountingOperation(Call->getMethodDecl()) ||
        shouldSkipCallArgs(Call, Call->getNumArgs(), Call->getDirectCallee(),
                           *F.Model, TFA, SM))
      return false;
    // The checker synthesizes `T &` for the implicit object parameter.
    ThisType =
        Ctx.getLValueReferenceType(Call->getObjectType().getCanonicalType());
    return F.Model->isUnsafePtr(ThisType).value_or(false);
  }

  /// Traces the origins of \p E as RawPtrRefCallArgsChecker traces an
  /// argument for a parameter of type \p SinkType.
  Trace traceArgument(const Expr *E, QualType SinkType, Context &C) {
    const PtrRefSafetyModel &M = *C.F.Model;
    Trace T;
    T.Accepted = tryToFindPtrOrigin(
        E, /*StopAtFirstRefCountedObj=*/true, M.checksForInteriorDestruction(),
        [&](const CXXRecordDecl *R) { return M.isSafePtr(R); },
        [&](QualType Ty) { return M.isSafePtrType(Ty); },
        [&](const Decl *D) { return M.isSafeDecl(D, SM); },
        [&](const Expr *Origin, bool IsSafe, bool /*FullExpressionTemporary*/,
            bool LifetimeBound) {
          CallArgOriginKind Kind = classifyCallArgOrigin(
              Origin, IsSafe, LifetimeBound, SinkType, M, EFA,
              [&](const Expr *Object) {
                Locations Ignored;
                Context Inner{C.FD, C.D, C.F, Ignored, C.ObjectOfCheckedCall};
                return traceArgument(Object, QualType(), Inner).Accepted;
              });
          if (Kind == CallArgOriginKind::Unsafe)
            return false;
          T.Sound = T.Sound && isSoundArgumentOrigin(Kind, Origin, C);
          return true;
        });
    return T;
  }

  /// \returns whether an origin RawPtrRefCallArgsChecker accepts as \p Kind
  /// keeps the object alive. Literals, `this` and what is reached through it
  /// (const members, "ensure" functions, CheckedPtr-capable members), and
  /// parameters, which the callers protect, do not count.
  bool isSoundArgumentOrigin(CallArgOriginKind Kind, const Expr *Origin,
                             Context &C) {
    switch (Kind) {
    case CallArgOriginKind::NullPtr:
      return true;
    case CallArgOriginKind::SafePtr:
      return isSoundSmartPointer(Origin, C);
    case CallArgOriginKind::OutlivesCall: {
      if (isa<CXXTemporaryObjectExpr>(Origin))
        return true;
      const auto *DRE = dyn_cast<DeclRefExpr>(Origin);
      const auto *V = DRE ? dyn_cast<VarDecl>(DRE->getDecl()) : nullptr;
      if (!V)
        return false;
      if (C.F.Model->isSafePtrType(V->getType()))
        return isSoundSmartPointer(Origin, C);
      return isSoundRawLocal(V, C);
    }
    default:
      return false;
    }
  }

  /// \returns whether \p V is a variable of \p FD's own automatic storage
  /// that is not a reference.
  static bool isOwnedLocal(const VarDecl *V, const FunctionDecl &FD) {
    return V && V->getDeclContext() == &FD && V->isLocalVarDecl() &&
           V->hasLocalStorage() && !V->getType()->isReferenceType() &&
           !V->hasAttr<BlocksAttr>() && !V->isInitCapture() &&
           !isa<DecompositionDecl>(V);
  }

  /// \returns whether \p E is an object that is never destroyed: an
  /// immortal variable, a const global smart pointer, or a singleton.
  static bool isImmortal(const Expr *E, const Family &F) {
    E = E->IgnoreParenImpCasts();
    if (const auto *DRE = dyn_cast<DeclRefExpr>(E)) {
      const auto *V = dyn_cast<VarDecl>(DRE->getDecl());
      return V && V->hasGlobalStorage() &&
             (isImmortalVar(V) || (V->getType().isConstQualified() &&
                                   F.Model->isSafePtrType(V->getType())));
    }
    if (const auto *Call = dyn_cast<CallExpr>(E))
      if (const FunctionDecl *Callee = Call->getDirectCallee())
        return isSingleton(Callee);
    return false;
  }

  /// \returns whether the smart pointer (or immortal object) \p Origin keeps
  /// the object alive while the dereference uses it.
  bool isSoundSmartPointer(const Expr *Origin, Context &C) {
    const Expr *E = Origin->IgnoreParenImpCasts();
    const PtrRefSafetyModel &M = *C.F.Model;
    // A temporary lives until the end of the full-expression.
    if (isa<MaterializeTemporaryExpr, CXXBindTemporaryExpr>(E) ||
        (E->isPRValue() && M.isSafePtrType(E->getType())))
      return true;
    if (isImmortal(E, C.F))
      return true;
    if (!M.isSafePtrType(E->getType()))
      return false;
    if (const auto *DRE = dyn_cast<DeclRefExpr>(E)) {
      const auto *V = dyn_cast<VarDecl>(DRE->getDecl());
      if (isOwnedLocal(V, C.FD)) {
        // A callee given the object cannot reach the variable, but the
        // arguments and other operands may reset it by name.
        if (!usesOf(C.FD).lookup(V).ReachableByNameOnly)
          return false;
        C.Relied.push_back(V->getLocation());
        return nothingElseRuns(C);
      }
    }
    // A member, element or global may be reset by any non-trivial code,
    // including the callee of a call on the object: the CallArgs checker
    // accepts `m.get()->f()`, though it reports `m->f()`.
    if (C.ObjectOfCheckedCall)
      return false;
    return isStorageValid(E, C.FD) && nothingElseRuns(C);
  }

  /// \returns whether the storage of the smart pointer \p E is valid as far
  /// as other obligations show: it is a variable of this function or a
  /// global, a member of `this` (whose dereferences the score does not
  /// charge), or reached through a dereference, which is charged on its own.
  static bool isStorageValid(const Expr *E, const FunctionDecl &FD) {
    E = E->IgnoreParenImpCasts();
    if (const auto *DRE = dyn_cast<DeclRefExpr>(E)) {
      const auto *V = dyn_cast<VarDecl>(DRE->getDecl());
      return V && !V->getType()->isReferenceType() && !isa<ParmVarDecl>(V) &&
             (V->hasGlobalStorage() || V->getDeclContext() == &FD);
    }
    if (isa<CXXThisExpr>(E))
      return true;
    if (const auto *ME = dyn_cast<MemberExpr>(E))
      return ME->isArrow() || isStorageValid(ME->getBase(), FD);
    if (const auto *ASE = dyn_cast<ArraySubscriptExpr>(E))
      return ASE->getBase()->getType()->isPointerType() ||
             isStorageValid(ASE->getBase(), FD);
    if (const auto *UO = dyn_cast<UnaryOperator>(E))
      return UO->getOpcode() == UO_Deref;
    return false;
  }

  /// \returns whether only trivial code (per TrivialFunctionAnalysis) may run
  /// between taking the raw pointer and the dereference: the whole
  /// full-expression, or, for the object of a checked call, its callee, its
  /// arguments and the other operands of the full-expression.
  bool nothingElseRuns(const Context &C) {
    const Expr *Full = C.D.FullExpression;
    if (!Full)
      return false;
    if (!C.ObjectOfCheckedCall)
      return TFA.isTrivial(Full);
    // `(g.get()->*resetting(g))()`, `resetting(g)(g.get())`.
    if (const auto *CE = dyn_cast<CallExpr>(C.D.Call);
        CE && !TFA.isTrivial(CE->getCallee()))
      return false;
    for (const Expr *Arg : argumentsOf(C.D.Call))
      if (!TFA.isTrivial(Arg))
        return false;
    llvm::SmallVector<const Stmt *, 8> Path;
    if (!findPath(Full, C.D.Call, Path))
      return false;
    for (unsigned I = 0; I + 1 < Path.size(); ++I)
      for (const Stmt *Child : Path[I]->children())
        if (Child && Child != Path[I + 1] && !TFA.isTrivial(Child))
          return false;
    return true;
  }

  /// \returns whether every value of the raw pointer local variable \p V
  /// keeps the object alive.
  bool isSoundRawLocal(const VarDecl *V, Context &C) {
    const PtrRefSafetyModel &M = *C.F.Model;
    QualType T = V->getType();
    if (V->getDeclContext() != &C.FD || !V->isLocalVarDecl() ||
        !V->hasLocalStorage() || V->isImplicit() || V->isInitCapture() ||
        isa<DecompositionDecl>(V) || V->hasAttr<BlocksAttr>() ||
        !isUnsafePtrForStorage(M, T).value_or(false) || !V->getInit())
      return false;
    C.Relied.push_back(V->getLocation());
    if (!traceLocalValue(V, V->getInit(), C))
      return false;
    // A reference cannot be rebound.
    if (T->isReferenceType())
      return true;
    const VarUses &U = usesOf(C.FD).lookup(V);
    if (!U.OnlyLoadedOrAssigned)
      return false;
    for (const BinaryOperator *Store : U.Stores) {
      C.Relied.push_back(Store->getOperatorLoc());
      if (!traceLocalValue(V, Store->getRHS(), C))
        return false;
    }
    return true;
  }

  /// \returns whether the value \p Value of \p V, traced as
  /// RawPtrRefLocalVarsChecker traces it, keeps the object alive: every
  /// origin is null, an immortal object, or a guardian that is a smart
  /// pointer local variable of the function reachable by its name only.
  /// Parameters and smart pointers reached through references, members or
  /// globals do not count.
  bool traceLocalValue(const VarDecl *V, const Expr *Value, Context &C) {
    const PtrRefSafetyModel &M = *C.F.Model;
    bool Sound = true;
    bool Accepted = tryToFindPtrOrigin(
        Value, /*StopAtFirstRefCountedObj=*/false,
        M.checksForInteriorDestruction(),
        [&](const CXXRecordDecl *R) { return M.isSafePtr(R); },
        [&](QualType Ty) { return M.isSafePtrType(Ty); },
        [&](const Decl *D) { return M.isSafeDecl(D, SM); },
        [&](const Expr *Origin, bool IsSafe, bool FullExpressionTemporary,
            bool LifetimeBound) {
          Guardian G;
          LocalVarOriginKind Kind = classifyLocalVarOrigin(
              V, Origin, IsSafe, FullExpressionTemporary, LifetimeBound,
              V->getType(), &C.FD, M, EFA, &G);
          if (Kind == LocalVarOriginKind::Unsafe)
            return false;
          Sound = Sound && isSoundLocalValueOrigin(Kind, Origin, G, C);
          return true;
        });
    return Accepted && Sound;
  }

  bool isSoundLocalValueOrigin(LocalVarOriginKind Kind, const Expr *Origin,
                               const Guardian &G, Context &C) {
    switch (Kind) {
    case LocalVarOriginKind::NullPtr:
      return true;
    case LocalVarOriginKind::SafePtr:
      return isImmortal(Origin, C.F);
    case LocalVarOriginKind::Guarded:
      if (G.Kind != GuardianKind::EnclosingScopeSmartPtr ||
          !isOwnedLocal(G.Decl, C.FD) ||
          !usesOf(C.FD).lookup(G.Decl).ReachableByNameOnly)
        return false;
      C.Relied.push_back(G.Decl->getLocation());
      return true;
    default:
      return false;
    }
  }

  const FunctionUses &usesOf(const FunctionDecl &FD) {
    auto [It, Inserted] = Uses.try_emplace(&FD);
    if (Inserted)
      UseScanner(It->second).TraverseDecl(&FD);
    return It->second;
  }

  /// \returns whether `[[clang::suppress]]` silences an analyzer report at
  /// \p Loc. Ranges of the whole translation unit are considered, a superset
  /// of the analyzer's (the declaration containing the report).
  bool isSuppressed(SourceLocation Loc) {
    if (!Suppressions) {
      Suppressions.emplace();
      SuppressionScanner(SM, Roots, *Suppressions)
          .TraverseDecl(Ctx.getTranslationUnitDecl());
    }
    Loc = SM.getExpansionLoc(Loc);
    auto Contains = [&](const SourceRangePair &Range) {
      return !SM.isBeforeInTranslationUnit(Loc, Range.first) &&
             !SM.isBeforeInTranslationUnit(Range.second, Loc);
    };
    if (llvm::any_of(Suppressions->AcrossFiles, Contains))
      return true;
    auto It = Suppressions->ByFile.find(SM.getFileID(Loc));
    return It != Suppressions->ByFile.end() &&
           llvm::any_of(It->second, Contains);
  }

  const SourceManager &SM;
  ASTContext &Ctx;
  const SystemRoots &Roots;
  llvm::SmallVector<Family, 2> Families;
  TrivialFunctionAnalysis TFA;
  EnsureFunctionAnalysis EFA;
  std::optional<SuppressionRanges> Suppressions;
  llvm::DenseMap<const FunctionDecl *, FunctionUses> Uses;
};

SaferCppModel::SaferCppModel(ASTContext &Ctx, const SystemRoots &Roots)
    : I(std::make_unique<Impl>(Ctx, Roots)) {}

SaferCppModel::~SaferCppModel() = default;

void SaferCppModel::decide(const FunctionDecl &FD, const Dereference &D,
                           Obligation &O) {
  I->decide(FD, D, O);
}

void SaferCppModel::decideArgument(const FunctionDecl &FD, const Expr *Call,
                                   const Expr *Arg, QualType ParamType,
                                   const Expr *FullExpression,
                                   CallArgument &A) {
  I->decideArgument(FD, Call, Arg, ParamType, FullExpression, A);
}
