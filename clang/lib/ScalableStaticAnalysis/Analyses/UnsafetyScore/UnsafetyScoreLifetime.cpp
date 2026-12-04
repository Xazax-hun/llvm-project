//===- UnsafetyScoreLifetime.cpp ------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The lifetime safety analysis tracks which loans (borrows of storage) each
// origin (a level of indirection of a pointer-like value) may hold. Its loan
// sets are may-sets over the values it models: a value it does not model,
// e.g. the result of an unannotated call, contributes no loan, rather than an
// unknown one. So to know that every value a pointer may hold is modeled, a
// forward must-analysis over the facts the analysis generated computes which
// origins are "exact": every value they may hold is the address of an object
// of the function's own automatic storage, and that object has not ended (or
// been invalidated, destroyed, or had its storage reused) on any path since.
//
// The state of the must-analysis has one bit per origin (is it exact) and one
// bit per borrowed object ("base": a variable or a lifetime-extended
// temporary; is it still alive). A base whose object a call may have ended is
// dead from then on: a borrow of it issued later is not exact either.
//
//===----------------------------------------------------------------------===//

#include "UnsafetyScoreLifetime.h"
#include "UnsafetyScoreLibrary.h"
#include "UnsafetyScoreParameters.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DynamicRecursiveASTVisitor.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/StmtCXX.h"
#include "clang/AST/TypeLoc.h"
#include "clang/Analysis/Analyses/LifetimeSafety/Facts.h"
#include "clang/Analysis/Analyses/LifetimeSafety/LifetimeAnnotations.h"
#include "clang/Analysis/Analyses/LifetimeSafety/LifetimeSafety.h"
#include "clang/Analysis/Analyses/LifetimeSafety/LoanPropagation.h"
#include "clang/Analysis/Analyses/LifetimeSafety/Loans.h"
#include "clang/Analysis/Analyses/LifetimeSafety/Origins.h"
#include "clang/Analysis/AnalysisDeclContext.h"
#include "clang/Analysis/CFG.h"
#include "clang/Analysis/FlowSensitive/DataflowWorklist.h"
#include "clang/Basic/Builtins.h"
#include "clang/Basic/DiagnosticSema.h"
#include "clang/Basic/SourceManager.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SetVector.h"
#include <optional>
#include <vector>

using namespace clang;
using namespace ssaf;
using namespace clang::lifetimes;
using namespace clang::lifetimes::internal;

namespace {

/// \returns whether \p VD is an automatic variable of \p FD itself, not of a
/// lambda, block or function enclosing it. Parameters are included.
bool isOwnAutomaticVariable(const ValueDecl *D, const FunctionDecl &FD) {
  const auto *VD = dyn_cast_or_null<VarDecl>(D);
  return VD && VD->hasLocalStorage() &&
         VD->getParentFunctionOrMethod() ==
             static_cast<const DeclContext *>(&FD);
}

/// \returns whether \p VD is a local pointer variable (not a parameter) of
/// \p FD that may be dereferenced.
bool isLocalPointer(const VarDecl *VD, const FunctionDecl &FD) {
  return isOwnAutomaticVariable(VD, FD) && !isa<ParmVarDecl>(VD) &&
         VD->getType()->isPointerType() && !VD->getType().isVolatileQualified();
}

/// \returns whether \p VD is a local view variable (not a parameter) of
/// \p FD.
bool isLocalView(const VarDecl *VD, const FunctionDecl &FD) {
  return isOwnAutomaticVariable(VD, FD) && !isa<ParmVarDecl>(VD) &&
         isViewType(VD->getType()) && !VD->getType().isVolatileQualified();
}

/// \returns whether \p MD is a member function of a view of the standard
/// library (an iterator, say), trusted not to end what it views, nor itself;
/// a const one does not change the view either.
bool isStdViewMethod(const CXXMethodDecl *MD) {
  return MD && MD->isImplicitObjectMemberFunction() &&
         MD->getParent()->isInStdNamespace() &&
         isViewType(MD->getFunctionObjectParameterType());
}

/// \returns whether \p FD is a function of the standard library: declared
/// in namespace `std`, or a member of a class that is.
bool isInStd(const FunctionDecl *FD) {
  if (const auto *MD = dyn_cast<CXXMethodDecl>(FD))
    return MD->getParent()->isInStdNamespace();
  return FD->isInStdNamespace();
}

/// \returns whether \p Ctor copies a view (implicitly, or as the standard
/// library does), or constructs a view of the standard library, which views
/// what it is given.
bool constructsViewExactly(const CXXConstructorDecl *Ctor) {
  return Ctor && isViewType(Ctor->getFunctionObjectParameterType()) &&
         (Ctor->getParent()->isInStdNamespace() ||
          (Ctor->isCopyOrMoveConstructor() && Ctor->isDefaulted()));
}

/// \returns the load of the variable that \p Pointer reads, as the implicit
/// cast of `p` in `*p`, if it reads one.
const ImplicitCastExpr *getVariableLoad(const Expr *Pointer) {
  const Expr *E = Pointer->IgnoreParens();
  while (const auto *Cast = dyn_cast<ImplicitCastExpr>(E)) {
    if (Cast->getCastKind() == CK_LValueToRValue)
      return isa<DeclRefExpr>(Cast->getSubExpr()->IgnoreParens()) ? Cast
                                                                  : nullptr;
    if (Cast->getCastKind() != CK_NoOp)
      return nullptr;
    E = Cast->getSubExpr()->IgnoreParens();
  }
  return nullptr;
}

const DeclRefExpr *getLoadedReference(const ImplicitCastExpr *Load) {
  return cast<DeclRefExpr>(Load->getSubExpr()->IgnoreParens());
}

const VarDecl *getLoadedVariable(const ImplicitCastExpr *Load) {
  return dyn_cast<VarDecl>(getLoadedReference(Load)->getDecl());
}

/// \returns whether a callee given an argument of type \p T may end the
/// lifetime of the object it designates: \p T is a pointer or reference to a
/// non-const object, at any level of indirection.
bool mayEndThrough(QualType T) {
  while (true) {
    QualType Pointee;
    if (const auto *Ref = T->getAs<ReferenceType>())
      Pointee = Ref->getPointeeType();
    else if (T->isAnyPointerType() || T->isBlockPointerType())
      Pointee = T->getPointeeType();
    else
      return false;
    if (!Pointee.isConstQualified())
      return true;
    T = Pointee;
  }
}

/// \returns whether an object of type \p T may hold pointers (or references,
/// or views): what a callee given it may end through them.
bool mayHoldPointers(QualType T, const ASTContext &Ctx,
                     llvm::SmallPtrSetImpl<const RecordDecl *> &Visited) {
  T = Ctx.getBaseElementType(T);
  if (T->isAnyPointerType() || T->isReferenceType() ||
      T->isBlockPointerType() || T->isMemberPointerType() ||
      lifetimes::isGslPointerType(T))
    return true;
  const RecordDecl *RD = T->getAsRecordDecl();
  if (!RD)
    return false;
  RD = RD->getDefinition();
  if (!RD)
    return true;
  if (!Visited.insert(RD).second)
    return false;
  if (llvm::any_of(RD->fields(), [&](const FieldDecl *F) {
        return mayHoldPointers(F->getType(), Ctx, Visited);
      }))
    return true;
  const auto *CRD = dyn_cast<CXXRecordDecl>(RD);
  return CRD && llvm::any_of(CRD->bases(), [&](const CXXBaseSpecifier &B) {
           return mayHoldPointers(B.getType(), Ctx, Visited);
         });
}

/// \returns whether \p E computes a pointer from another by arithmetic.
bool isPointerArithmetic(const Expr *E) {
  if (!E)
    return false;
  if (isa<ArraySubscriptExpr>(E))
    return true;
  if (const auto *UO = dyn_cast<UnaryOperator>(E))
    return UO->isIncrementDecrementOp() &&
           UO->getSubExpr()->getType()->isPointerType();
  if (const auto *BO = dyn_cast<BinaryOperator>(E))
    return (BO->isAdditiveOp() || BO->getOpcode() == BO_AddAssign ||
            BO->getOpcode() == BO_SubAssign) &&
           BO->getType()->isPointerType();
  return false;
}

/// \returns \p E without parentheses, full-expression cleanups, temporary
/// bindings and no-op conversions.
const Expr *stripTemporaries(const Expr *E) {
  while (true) {
    E = E->IgnoreParens();
    if (const auto *EWC = dyn_cast<ExprWithCleanups>(E))
      E = EWC->getSubExpr();
    else if (const auto *MTE = dyn_cast<MaterializeTemporaryExpr>(E))
      E = MTE->getSubExpr();
    else if (const auto *BTE = dyn_cast<CXXBindTemporaryExpr>(E))
      E = BTE->getSubExpr();
    else if (const auto *Cast = dyn_cast<CastExpr>(E);
             Cast && Cast->getCastKind() == CK_NoOp)
      E = Cast->getSubExpr();
    else
      return E;
  }
}

/// \returns whether the lifetime safety analysis propagates the borrows of
/// an argument (or the object) of \p Call into its result, for a
/// `lifetimebound` parameter (or method), declared or inferred; not for
/// `std::move` and the like, whose result is their argument.
bool propagatesLifetimeBound(const CallExpr *Call) {
  lifetimes::FunctionCallInfo Info(Call);
  if (!Info.FD || lifetimes::isStdReferenceCast(Info.FD))
    return false;
  for (unsigned I = 0; I < Info.Args.size(); ++I)
    if (lifetimes::getTrackedArgInfo(Info.FD, Info.Args, I))
      return true;
  return false;
}

/// \returns the braced list \p E initializes a class object with, if it is
/// one, in its semantic form.
const InitListExpr *getInitList(const Expr *E) {
  if (!E)
    return nullptr;
  const auto *ILE = dyn_cast<InitListExpr>(stripTemporaries(E));
  if (!ILE || !ILE->getType()->isRecordType())
    return nullptr;
  if (!ILE->isSemanticForm())
    ILE = ILE->getSemanticForm();
  return ILE;
}

/// \returns whether \p VD is a local variable (not a parameter) of \p FD of
/// class type initialized by a braced list.
bool isLocalAggregate(const VarDecl *VD, const FunctionDecl &FD) {
  return isOwnAutomaticVariable(VD, FD) && !isa<ParmVarDecl>(VD) &&
         VD->getType()->isRecordType() &&
         !VD->getType().isVolatileQualified() && getInitList(VD->getInit());
}

/// \returns the variable \p Arg, an argument passed by value, copies: what a
/// copy or move constructor (or, in C, a load) is given.
const DeclRefExpr *getCopiedVariable(const Expr *Arg) {
  const Expr *E = stripTemporaries(Arg);
  if (const auto *Copy = dyn_cast<CXXConstructExpr>(E)) {
    if (!Copy->getConstructor()->isCopyOrMoveConstructor() ||
        Copy->getNumArgs() < 1)
      return nullptr;
    E = stripTemporaries(Copy->getArg(0));
  } else if (const auto *Load = dyn_cast<ImplicitCastExpr>(E);
             Load && Load->getCastKind() == CK_LValueToRValue) {
    E = Load->getSubExpr()->IgnoreParens();
  } else {
    return nullptr;
  }
  return dyn_cast<DeclRefExpr>(E);
}

/// Collects into \p Out the pointers that the braced list \p ILE initializes
/// the pointer fields of a class object with (and those of the class objects
/// it holds by value). \returns false if a field may hold pointers some
/// other way (a reference, an array, a view, a union, a base class).
bool collectPointerInits(const InitListExpr *ILE, const ASTContext &Ctx,
                         llvm::SmallVectorImpl<const Expr *> &Out) {
  const auto *RD = ILE->getType()->getAsRecordDecl();
  if (!RD || RD->isUnion())
    return false;
  if (const auto *CRD = dyn_cast<CXXRecordDecl>(RD); CRD && CRD->getNumBases())
    return false;
  unsigned I = 0;
  for (const FieldDecl *F : RD->fields()) {
    if (F->isUnnamedBitField())
      continue;
    const Expr *Init = I < ILE->getNumInits() ? ILE->getInit(I) : nullptr;
    ++I;
    QualType T = F->getType();
    if (T->isObjectPointerType() && !T.isVolatileQualified()) {
      if (!Init)
        return false;
      Out.push_back(Init);
      continue;
    }
    llvm::SmallPtrSet<const RecordDecl *, 4> Visited;
    if (!mayHoldPointers(T, Ctx, Visited))
      continue;
    const InitListExpr *Inner = T->isRecordType() ? getInitList(Init) : nullptr;
    if (!Inner || !collectPointerInits(Inner, Ctx, Out))
      return false;
  }
  return true;
}

/// Looks at the code of a function (not of the lambdas and blocks in it,
/// which are analyzed on their own, nor of default arguments, which cannot
/// name its variables) for:
///  - control flow the CFG does not model: exceptions, indirect gotos,
///    inline assembly (which may also do anything with its operands),
///    functions that return twice, coroutines;
///  - the local pointer variables whose value only changes by an assignment
///    to them, which the analysis sees: every reference to them reads them,
///    assigns them, or increments or decrements them, and the result of the
///    assignment or increment is only read. Taking their address, binding a
///    reference to them (or to the result of assigning them), or capturing
///    them by reference disqualifies them, as their value could then change
///    through the alias. Likewise the local view variables (isViewType) that
///    are only copied, iterated over by a range-based for (a view of the
///    standard library), or that const member functions of the standard
///    library are called on, which change nothing;
///  - the expressions designating objects whose lifetime an operation may
///    end, or whose storage it may reuse: arguments of calls through which a
///    non-const object is reachable, objects of non-const member calls,
///    placement arguments of `new`, objects of pseudo-destructor calls. The
///    member functions of the views of the standard library, and the calls
///    given a view of elements it cannot change by value
///    (viewsConstElements), end nothing;
///  - the variables lambdas and blocks capture by reference, which they may
///    end behind the analysis' back.
class FunctionScanner : public ConstDynamicRecursiveASTVisitor {
public:
  explicit FunctionScanner(const FunctionDecl &FD) : FD(FD) {
    ShouldVisitImplicitCode = true;
  }

  /// Whether the function has control flow the CFG does not model.
  bool Refused = false;
  /// The local pointer variables, mapped to whether they are unaliased.
  llvm::MapVector<const VarDecl *, bool> Pointers;
  /// An expression designating an object an operation may end.
  struct Ending {
    const Expr *Object;
    /// Whether the operation may end the object itself, rather than only
    /// what is reachable through it (it only sees it through a const path).
    bool EndsObject;
    /// The call or construction given the object, if the operation is one.
    const Expr *Call = nullptr;
    /// Whether it is the object of a member call, which may end what it
    /// holds pointers to even when the method is const.
    bool IsObject = false;
    /// Whether the callee is given a copy of it, through which it may only
    /// end what the copy holds pointers to.
    bool ByValue = false;
  };
  llvm::SmallVector<Ending> Endings;
  /// The pointers `delete` is given.
  llvm::SmallVector<const Expr *> Deletions;
  /// Variables captured by reference.
  llvm::SmallPtrSet<const ValueDecl *, 4> CapturedByReference;
  /// The variables a range-based for over a view of the library declares
  /// (`__range`, `__begin`, `__end`): only the loop uses them, to iterate
  /// with operations of the library that end nothing.
  llvm::SmallPtrSet<const ValueDecl *, 4> RangeVariables;
  /// The local variables of class type initialized by a braced list, mapped
  /// to whether they are only copied into by-value arguments, or have their
  /// fields holding no pointers read.
  llvm::MapVector<const VarDecl *, bool> Aggregates;

  bool VisitDeclRefExpr(const DeclRefExpr *DRE) override {
    const auto *VD = dyn_cast<VarDecl>(DRE->getDecl());
    if (isLocalAggregate(VD, FD)) {
      bool &Copied = Aggregates.try_emplace(VD, true).first->second;
      if (DRE->refersToEnclosingVariableOrCapture() ||
          !AllowedAggregateRefs.contains(DRE))
        Copied = false;
      return true;
    }
    if (!isLocalPointer(VD, FD) && !isLocalView(VD, FD))
      return true;
    bool &Unaliased = Pointers.try_emplace(VD, true).first->second;
    // In the body of a lambda that captures the variable by copy, it names
    // the copy. The capture itself reads the variable.
    if (DRE->refersToEnclosingVariableOrCapture() && !Lambdas.empty() &&
        capturesByCopy(*Lambdas.front(), VD))
      return true;
    if (DRE->refersToEnclosingVariableOrCapture() || !Allowed.contains(DRE))
      Unaliased = false;
    return true;
  }

  // Parents are visited before their children.
  bool VisitStmt(const Stmt *S) override {
    noteUnaliasedResults(S, Unaliased);
    return true;
  }
  bool VisitImplicitCastExpr(const ImplicitCastExpr *ICE) override {
    if (ICE->getCastKind() == CK_LValueToRValue) {
      allow(ICE->getSubExpr());
      // Reading a field of a local aggregate that holds no pointers.
      llvm::SmallPtrSet<const RecordDecl *, 4> Visited;
      const Expr *E = ICE->getSubExpr()->IgnoreParens();
      if (isa<MemberExpr>(E) &&
          !mayHoldPointers(E->getType(), FD.getASTContext(), Visited)) {
        while (const auto *ME = dyn_cast<MemberExpr>(E)) {
          if (ME->isArrow())
            return true;
          E = ME->getBase()->IgnoreParens();
        }
        if (const auto *DRE = dyn_cast<DeclRefExpr>(E))
          AllowedAggregateRefs.insert(DRE);
      }
    }
    return true;
  }
  bool VisitBinaryOperator(const BinaryOperator *BO) override {
    switch (BO->getOpcode()) {
    case BO_Assign:
    case BO_AddAssign:
    case BO_SubAssign:
      if (resultIsUnaliased(BO))
        allow(BO->getLHS());
      break;
    default:
      break;
    }
    return true;
  }
  bool VisitUnaryOperator(const UnaryOperator *UO) override {
    if (UO->isIncrementDecrementOp() && resultIsUnaliased(UO))
      allow(UO->getSubExpr());
    return true;
  }

  bool TraverseLambdaExpr(const LambdaExpr *L) override {
    for (const LambdaCapture &C : L->captures())
      if (C.capturesVariable() && C.getCaptureKind() == LCK_ByRef)
        CapturedByReference.insert(C.getCapturedVar());
    // An init-capture by reference refers to what its initializer does.
    for (const LambdaCapture &C : L->captures())
      if (C.capturesVariable() && C.getCaptureKind() == LCK_ByRef)
        if (const auto *VD = dyn_cast<VarDecl>(C.getCapturedVar());
            VD && VD->isInitCapture())
          Refused = true;
    for (const Expr *Init : L->capture_inits())
      if (Init && !TraverseStmt(Init))
        return false;
    Lambdas.push_back(L);
    ++Nested;
    bool Result = TraverseStmt(L->getBody());
    --Nested;
    Lambdas.pop_back();
    return Result;
  }
  bool TraverseBlockDecl(const BlockDecl *BD) override {
    for (const BlockDecl::Capture &C : BD->captures())
      if (C.isByRef())
        CapturedByReference.insert(C.getVariable());
    ++Nested;
    bool Result = ConstDynamicRecursiveASTVisitor::TraverseBlockDecl(BD);
    --Nested;
    return Result;
  }
  bool TraverseCXXDefaultArgExpr(const CXXDefaultArgExpr *E) override {
    ++Nested;
    bool Result = ConstDynamicRecursiveASTVisitor::TraverseCXXDefaultArgExpr(E);
    --Nested;
    return Result;
  }
  bool TraverseParmVarDecl(const ParmVarDecl *D) override {
    ++Nested;
    bool Result = ConstDynamicRecursiveASTVisitor::TraverseParmVarDecl(D);
    --Nested;
    return Result;
  }

  // A range-based for over a view of the library binds a reference to it,
  // only to call its const `begin()` and `end()`.
  bool VisitCXXForRangeStmt(const CXXForRangeStmt *S) override {
    const Expr *Range = S->getRangeInit();
    if (Range && isViewType(Range->getType()))
      if (const CXXRecordDecl *RD = Range->getType()->getAsCXXRecordDecl();
          RD && RD->isInStdNamespace()) {
        allowView(Range);
        for (const DeclStmt *DS :
             {S->getRangeStmt(), S->getBeginStmt(), S->getEndStmt()})
          if (DS)
            for (const Decl *D : DS->decls())
              if (const auto *VD = dyn_cast<VarDecl>(D))
                RangeVariables.insert(VD);
      }
    return true;
  }

  bool VisitCXXTryStmt(const CXXTryStmt *) override { return refuse(); }
  bool VisitSEHTryStmt(const SEHTryStmt *) override { return refuse(); }
  bool VisitIndirectGotoStmt(const IndirectGotoStmt *) override {
    return refuse();
  }
  bool VisitAsmStmt(const AsmStmt *) override { return refuse(); }
  bool VisitCoroutineBodyStmt(const CoroutineBodyStmt *) override {
    return refuse();
  }

  bool VisitCallExpr(const CallExpr *CE) override {
    if (Nested)
      return true;
    const FunctionDecl *Callee = CE->getDirectCallee();
    if (Callee && (Callee->hasAttr<ReturnsTwiceAttr>() ||
                   (Callee->getBuiltinID() &&
                    FD.getASTContext().BuiltinInfo.isReturnsTwice(
                        Callee->getBuiltinID()))))
      Refused = true;
    if (const auto *PD = dyn_cast<CXXPseudoDestructorExpr>(
            CE->getCallee()->IgnoreParens())) {
      Endings.push_back({PD->getBase(), true});
      return true;
    }
    llvm::ArrayRef<const Expr *> Args(CE->getArgs(), CE->getNumArgs());
    const auto *Method = dyn_cast_or_null<CXXMethodDecl>(Callee);
    // A member function of a view of the library (`++it`) ends neither it
    // nor what it views; a const one does not change it either.
    bool StdView = isStdViewMethod(Method);
    if (const auto *MCE = dyn_cast<CXXMemberCallExpr>(CE)) {
      if (const Expr *Object = MCE->getImplicitObjectArgument()) {
        if (StdView && Method->isConst())
          allowView(Object);
        else if (!StdView)
          Endings.push_back({Object, !Method || !Method->isConst(), CE,
                             /*IsObject=*/true});
      }
    } else if (isa<CXXOperatorCallExpr>(CE) && Method && !Args.empty()) {
      // The object of an operator that is a member function is its first
      // argument; a static operator does not take it.
      if (Method->isImplicitObjectMemberFunction()) {
        if (StdView && Method->isConst())
          allowView(Args.front());
        else if (!StdView)
          Endings.push_back(
              {Args.front(), !Method->isConst(), CE, /*IsObject=*/true});
        Args = Args.drop_front();
      } else if (Method->isStatic()) {
        Args = Args.drop_front();
      }
    }
    addArguments(getCalleePrototype(CE), Args, CE);
    return true;
  }

  bool VisitCXXConstructExpr(const CXXConstructExpr *CCE) override {
    if (Nested)
      return true;
    // Copying a view reads it. Such a construction only views what it is
    // given; it ends nothing.
    if (constructsViewExactly(CCE->getConstructor())) {
      if (CCE->getNumArgs() == 1 && isViewType(CCE->getArg(0)->getType()))
        allowView(CCE->getArg(0));
      return true;
    }
    addArguments(
        CCE->getConstructor()->getType()->getAs<FunctionProtoType>(),
        llvm::ArrayRef<const Expr *>(CCE->getArgs(), CCE->getNumArgs()), CCE);
    return true;
  }

  bool VisitCXXDeleteExpr(const CXXDeleteExpr *DE) override {
    if (!Nested)
      Deletions.push_back(DE->getArgument());
    return true;
  }

  bool VisitCXXNewExpr(const CXXNewExpr *NE) override {
    if (Nested)
      return true;
    // Placement new may reuse the storage of what its arguments point to.
    for (const Expr *Arg : NE->placement_arguments())
      Endings.push_back({Arg, true});
    return true;
  }

  // Unevaluated operands do not alias anything, but the size of a
  // variable-length array is computed.
  bool
  TraverseUnaryExprOrTypeTraitExpr(const UnaryExprOrTypeTraitExpr *E) override {
    QualType T = E->isArgumentType() ? E->getArgumentType()
                                     : E->getArgumentExpr()->getType();
    if (T->isVariablyModifiedType())
      return ConstDynamicRecursiveASTVisitor::TraverseUnaryExprOrTypeTraitExpr(
          E);
    return true;
  }
  bool TraverseDecltypeTypeLoc(DecltypeTypeLoc, bool) override { return true; }

private:
  bool refuse() {
    if (!Nested)
      Refused = true;
    return true;
  }

  /// \returns whether the result of the assignment or increment \p E does
  /// not designate what it changes afterwards.
  bool resultIsUnaliased(const Expr *E) const {
    return !E->isGLValue() || Unaliased.contains(E);
  }

  /// Records the arguments \p Args of \p Call, passed to the parameters of
  /// \p Proto, through which the callee may end an object.
  void addArguments(const FunctionProtoType *Proto,
                    llvm::ArrayRef<const Expr *> Args, const Expr *Call) {
    const auto *CE = dyn_cast<CallExpr>(Call);
    const FunctionDecl *Callee = CE ? CE->getDirectCallee() : nullptr;
    for (auto [I, Arg] : llvm::enumerate(Args)) {
      if (isa<CXXDefaultArgExpr>(Arg))
        continue;
      // A variadic argument is passed by value.
      QualType T = Proto && I < Proto->getNumParams() ? Proto->getParamType(I)
                                                      : Arg->getType();
      if (T->isRecordType())
        if (const DeclRefExpr *Copied = getCopiedVariable(Arg))
          AllowedAggregateRefs.insert(Copied);
      // A pointer bound to a const reference cannot change through it.
      if (const auto *Ref = T->getAs<ReferenceType>();
          Ref && Ref->getPointeeType().isConstQualified() &&
          Ref->getPointeeType()->isPointerType())
        allowThroughNoOp(Arg);
      // What is passed by value (a view, an object holding pointers), or
      // through a non-const pointer or reference, may be ended; through a
      // const one, only what it points to may be. A view of elements it
      // cannot change is as a pointer to const.
      bool ByValue = !T->isReferenceType() && !T->isAnyPointerType();
      if (ByValue && isViewType(T) && viewsConstElements(T))
        continue;
      // Nor does a function of the library given one of its views (`it !=
      // end` comparing iterators).
      QualType View = T.getNonReferenceType();
      if (Callee && isInStd(Callee) && isViewType(View) &&
          View->getAsCXXRecordDecl()->isInStdNamespace())
        continue;
      Endings.push_back({Arg, ByValue || mayEndThrough(T), Call,
                         /*IsObject=*/false, ByValue});
    }
  }

  /// \returns whether \p L captures \p VD by copy.
  static bool capturesByCopy(const LambdaExpr &L, const VarDecl *VD) {
    return llvm::any_of(L.captures(), [&](const LambdaCapture &C) {
      return C.capturesVariable() && C.getCapturedVar() == VD &&
             C.getCaptureKind() == LCK_ByCopy;
    });
  }

  void allow(const Expr *E) {
    if (const auto *DRE = dyn_cast<DeclRefExpr>(E->IgnoreParens()))
      Allowed.insert(DRE);
  }

  /// Allows the reference \p E that is only read, through no-op conversions
  /// (to const).
  void allowThroughNoOp(const Expr *E) {
    while (true) {
      E = E->IgnoreParens();
      const auto *Cast = dyn_cast<ImplicitCastExpr>(E);
      if (!Cast || Cast->getCastKind() != CK_NoOp)
        break;
      E = Cast->getSubExpr();
    }
    allow(E);
  }

  /// Allows the reference to a view \p E that is only read.
  void allowView(const Expr *E) {
    if (isViewType(E->IgnoreParenImpCasts()->getType()))
      allowThroughNoOp(E);
  }

  const FunctionDecl &FD;
  /// The lambdas being traversed, outermost first.
  llvm::SmallVector<const LambdaExpr *> Lambdas;
  /// How many enclosing lambda bodies, blocks and default arguments there
  /// are.
  unsigned Nested = 0;
  llvm::DenseSet<const DeclRefExpr *> Allowed;
  llvm::DenseSet<const Expr *> Unaliased;
  /// The references to local aggregates that copy them into by-value
  /// arguments, or read their fields holding no pointers.
  llvm::DenseSet<const DeclRefExpr *> AllowedAggregateRefs;
};

/// Records what the analysis reports: the borrows it reports as dangling or
/// invalidated, and the uses it reports them at; the parameters it reports
/// escaping despite `noescape`; what it reports about `lifetimebound`.
class ReportRecorder final : public LifetimeSafetySemaHelper {
public:
  llvm::DenseSet<const Expr *> Borrows;
  llvm::DenseSet<const Expr *> Uses;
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

  void reportUseAfterScope(const Expr *IssueExpr, const UseSite &Use,
                           const Expr *, SourceLocation,
                           llvm::ArrayRef<const Expr *>) override {
    recordBorrow(IssueExpr);
    recordUse(Use);
  }
  void reportUseAfterReturn(const Expr *IssueExpr, const Expr *, const Expr *,
                            llvm::ArrayRef<const Expr *>) override {
    recordBorrow(IssueExpr);
    ReturnsUnannotated = true;
  }
  void reportDanglingField(const Expr *IssueExpr, const FieldDecl *,
                           const Expr *, bool, SourceLocation,
                           llvm::ArrayRef<const Expr *>) override {
    recordBorrow(IssueExpr);
  }
  void reportDanglingGlobal(const Expr *IssueExpr, const VarDecl *,
                            const Expr *, SourceLocation,
                            llvm::ArrayRef<const Expr *>, bool) override {
    recordBorrow(IssueExpr);
  }
  void reportUseAfterInvalidation(const Expr *IssueExpr, const UseSite &Use,
                                  const Expr *,
                                  llvm::ArrayRef<const Expr *>) override {
    recordBorrow(IssueExpr);
    recordUse(Use);
  }
  void reportUseAfterInvalidation(const ParmVarDecl *, const UseSite &Use,
                                  const Expr *,
                                  llvm::ArrayRef<const Expr *>) override {
    recordUse(Use);
  }
  void reportInvalidatedField(const Expr *IssueExpr, const FieldDecl *,
                              const Expr *,
                              llvm::ArrayRef<const Expr *>) override {
    recordBorrow(IssueExpr);
  }
  void reportInvalidatedGlobal(const Expr *IssueExpr, const VarDecl *,
                               const Expr *,
                               llvm::ArrayRef<const Expr *>) override {
    recordBorrow(IssueExpr);
  }

private:
  void recordBorrow(const Expr *IssueExpr) {
    if (IssueExpr)
      Borrows.insert(IssueExpr);
  }
  void recordUse(const UseSite &Use) {
    if (const Expr *E = Use.getExpr())
      Uses.insert(E->IgnoreParenImpCasts());
  }
};

/// A dereference whose pointer is an unaliased local pointer variable.
struct Query {
  const Expr *Site;
  /// The reference to the variable the dereference reads.
  const DeclRefExpr *Variable;
  /// The origin of the variable's value.
  OriginID Value;
};

/// A dereference whose pointer is the result of a call.
struct CallQuery {
  const Expr *Site;
  /// The origin of the call's result.
  OriginID Value;
};

/// An access through a view.
struct ViewQuery {
  const Expr *Site;
  /// The view, as the access uses it.
  const Expr *View;
  /// The origin of what the view views.
  OriginID Value;
  /// For the accesses of a range-based for over the view, the iterator
  /// each iteration dereferences (\c Site).
  const Expr *Iterator = nullptr;
};

/// A pointer argument of a call.
struct ArgumentQuery {
  /// The call or construction.
  const Expr *Call;
  const Expr *Arg;
  /// The origin of the argument's value.
  OriginID Value;
  /// Whether it is queried where its value is computed rather than where
  /// the call uses it: the pointer a braced list initializes a field of a
  /// by-value argument with, which the call does not use on its own.
  bool AtWriters = false;
};

/// A by-value argument of class type that copies a local variable
/// initialized by a braced list (FunctionScanner::Aggregates).
struct AggregateQuery {
  /// The call or construction.
  const Expr *Call;
  const Expr *Arg;
  /// The reference to the variable the argument copies.
  const DeclRefExpr *Ref;
  /// The pointers the fields of the variable are initialized with, and the
  /// origins of their values (none for a null pointer, say, which is not
  /// proven: the caller decides it).
  llvm::SmallVector<std::pair<const Expr *, std::optional<OriginID>>, 2> Inits;
};

/// What a borrowed object is: a variable or a temporary.
using Base = const void *;

class ExactOriginAnalysis {
public:
  ExactOriginAnalysis(const FunctionDecl &FD, AnalysisDeclContext &AC,
                      LifetimeSafetyAnalysis &Analysis,
                      const ReportRecorder &Reports, bool HasMoves)
      : FD(FD), AC(AC), Diags(FD.getASTContext().getDiagnostics()),
        FactMgr(Analysis.getFactManager()),
        Loans(Analysis.getLoanPropagation()), Origins(FactMgr.getOriginMgr()),
        Reports(Reports), HasMoves(HasMoves),
        NumOrigins(Origins.getNumOrigins()) {
    for (const Origin &O : Origins.getOrigins()) {
      if (const ValueDecl *D = O.getDecl())
        DeclsWithOrigins.insert(D);
      else if (const Expr *E = O.getExpr())
        ExprsWithOrigins.insert(E);
    }
    // A reference cannot be rebound, so what a reference variable of the
    // function (a parameter or a local) refers to only changes when it is
    // initialized.
    for (const ValueDecl *D : DeclsWithOrigins)
      if (D->getType()->isReferenceType() && isOwnAutomaticVariable(D, FD))
        ExactSources.insert(
            Origins.getOrCreateList(cast<VarDecl>(D))->getOuterOriginID());
    for (const Loan *L : FactMgr.getLoanMgr().getLoans())
      if (Base B = getBase(*L);
          B && BaseIndex.try_emplace(B, Bases.size()).second)
        Bases.push_back(B);
  }

  /// Makes the value of \p VD a source of exact values: the analysis sees
  /// every change of it.
  void addUnaliasedVariable(const VarDecl *VD) {
    if (OriginList *List = getExistingList(VD))
      ExactSources.insert(List->getOuterOriginID());
  }

  /// Asks whether the dereference \p Site, whose pointer is \p Load of an
  /// unaliased variable, is proven.
  void addQuery(const Expr *Site, const ImplicitCastExpr *Load) {
    if (OriginList *List = getExistingList(getLoadedVariable(Load)))
      Queries.try_emplace(Load, Query{Site, getLoadedReference(Load),
                                      List->getOuterOriginID()});
  }

  /// Asks whether the dereference \p Site, whose pointer is the result of
  /// \p Call, is proven.
  void addCallQuery(const Expr *Site, const Expr *Call) {
    bool Missing;
    if (OriginList *List = getExistingList(Call, Missing);
        List && !Call->isGLValue())
      CallQueries.push_back({Site, List->getOuterOriginID()});
  }

  /// Asks whether the access \p Site through the view \p View is proven:
  /// whether what the view holds where the access uses it only borrows live
  /// objects, as for the dereference of a pointer. For a range-based for
  /// over the view, \p Site is the dereference of the iterator each
  /// iteration makes: what the view holds where the loop reads it must
  /// borrow live objects, which must still be alive at each iteration (the
  /// view itself is not used in the loop, so the analysis does not keep
  /// its borrows there).
  void addViewQuery(const Expr *Site, const Expr *View) {
    std::optional<OriginID> Value = getExactValue(View);
    if (!Value)
      return;
    ViewQuery Q{Site, View, *Value};
    if (const auto *Call = dyn_cast<CallExpr>(Site)) {
      lifetimes::FunctionCallInfo Info(Call);
      if (!Info.Args.empty() &&
          Info.Args.front()->IgnoreParens() != View->IgnoreParens())
        Q.Iterator = Info.Args.front();
    } else if (const auto *UO = dyn_cast<UnaryOperator>(Site);
               UO && UO->getOpcode() == UO_Deref) {
      Q.Iterator = UO->getSubExpr();
    } else if (Site != View) {
      return;
    }
    ViewQueries.push_back(Q);
  }

  /// Asks whether every value the pointer argument \p Arg of \p Call may
  /// have is the address of a live object, where the call is made. What the
  /// call itself may do to the object (end it, through a non-const pointer)
  /// is the callee's concern, so it is not considered. \p AtWriters if it is
  /// the pointer a braced list given to the call initializes a field with.
  void addArgumentQuery(const Expr *Call, const Expr *Arg,
                        bool AtWriters = false) {
    if (std::optional<OriginID> Value = getExactValue(Arg))
      ArgumentQueries.push_back({Call, Arg, *Value, AtWriters});
  }

  /// Asks whether every pointer \p Inits, those initializing the fields of
  /// the local variable \p Ref names, may be is the address of a live
  /// object, where they are computed and where \p Call copies the variable
  /// as its argument \p Arg.
  void addAggregateQuery(const Expr *Call, const Expr *Arg,
                         const DeclRefExpr *Ref,
                         llvm::ArrayRef<const Expr *> Inits) {
    AggregateQuery Q{Call, Arg, Ref, {}};
    for (const Expr *Init : Inits) {
      bool Missing;
      OriginList *List = getExistingList(Init, Missing);
      Q.Inits.push_back({Init, List ? std::optional(List->getOuterOriginID())
                                    : std::nullopt});
    }
    AggregateQueries.push_back(std::move(Q));
  }

  bool hasQueries() const {
    return !Queries.empty() || !ArgumentQueries.empty() ||
           !CallQueries.empty() || !ViewQueries.empty() ||
           !AggregateQueries.empty();
  }

  /// Prepares the analysis given the scan of the function. \returns false if
  /// it cannot be done soundly.
  bool prepare(const FunctionScanner &Scanner) {
    indexHolders();
    // A base escapes when a variable the analysis does not follow (a global,
    // a field, an aliased pointer) or a closure holds it: anything may then
    // end it. Variables captured by reference may be ended by the closure.
    // The variables of a range-based for over a view of the library are
    // followed by the loop alone (FunctionScanner::RangeVariables).
    for (const auto &[B, Holders] : BaseHolders)
      if (llvm::any_of(Holders, [&](OriginID OID) {
            const ValueDecl *D = Origins.getOrigin(OID).getDecl();
            return escapesInto(OID) &&
                   !(D && Scanner.RangeVariables.contains(D));
          }))
        Escaped.insert(B);
    for (const ValueDecl *D : Scanner.CapturedByReference)
      Escaped.insert(D);
    for (const FunctionScanner::Ending &E : Scanner.Endings) {
      // A copy of an object holding pointers may end what they point to,
      // as the pointers given by value would.
      if (E.ByValue && E.Call) {
        if (const InitListExpr *ILE = getInitList(E.Object)) {
          llvm::SmallVector<const Expr *, 2> Inits;
          if (collectPointerInits(ILE, FD.getASTContext(), Inits))
            for (const Expr *Init : Inits)
              if (!addEnding(Init, /*EndsObject=*/true, E.Call))
                return false;
          continue;
        }
        if (const DeclRefExpr *Ref = getCopiedVariable(E.Object)) {
          const auto *VD = dyn_cast<VarDecl>(Ref->getDecl());
          if (VD && Scanner.Aggregates.lookup(VD)) {
            addAggregateEnding(Ref, *VD, E.Call);
            continue;
          }
        }
      }
      if (!addEnding(E.Object, E.EndsObject, E.Call))
        return false;
    }
    // An argument is passed where it is used by the call (the pointer a
    // braced list initializes a field with, where it is computed).
    for (auto [I, Q] : llvm::enumerate(ArgumentQueries)) {
      llvm::ArrayRef<const Fact *> Points;
      if (auto It = UseFacts.find(Q.Arg->IgnoreParens()); It != UseFacts.end())
        Points = It->second;
      else if (auto W = Writers.find(Q.Value);
               Q.AtWriters && W != Writers.end())
        Points = W->second;
      for (const Fact *F : Points)
        ArgumentPoints[F].push_back(I);
      PendingPoints[Q.Call] += Points.size();
    }
    // The result of a call, where the call computes it.
    for (auto [I, Q] : llvm::enumerate(CallQueries))
      if (auto W = Writers.find(Q.Value); W != Writers.end())
        for (const Fact *F : W->second)
          CallPoints[F].push_back(I);
    // A view, where the access uses it, or else (the range of a for) where
    // it is computed; the iterator of a range-based for, where it is used,
    // or else computed.
    auto PointsOf = [&](const Expr *E) -> llvm::ArrayRef<const Fact *> {
      if (auto It = UseFacts.find(E->IgnoreParens()); It != UseFacts.end())
        return It->second;
      bool Missing;
      if (OriginList *List = getExistingList(E, Missing))
        if (auto W = Writers.find(List->getOuterOriginID()); W != Writers.end())
          return W->second;
      return {};
    };
    RangeResults.resize(ViewQueries.size());
    for (auto [I, Q] : llvm::enumerate(ViewQueries)) {
      for (const Fact *F : PointsOf(Q.View))
        ViewPoints[F].push_back(I);
      if (Q.Iterator)
        for (const Fact *F : PointsOf(Q.Iterator))
          IteratorPoints[F].push_back(I);
    }
    // A copy of a local aggregate, where its pointers are computed and where
    // the call copies it.
    for (auto [I, Q] : llvm::enumerate(AggregateQueries)) {
      for (auto [J, Init] : llvm::enumerate(Q.Inits))
        if (auto W = Init.second ? Writers.find(*Init.second) : Writers.end();
            W != Writers.end())
          for (const Fact *F : W->second)
            InitPoints[F].push_back({I, J});
      bool Missing;
      OriginList *List = getExistingList(Q.Ref, Missing);
      if (!List)
        continue;
      if (auto W = Writers.find(List->getOuterOriginID()); W != Writers.end()) {
        for (const Fact *F : W->second)
          CopyPoints[F].push_back(I);
        PendingPoints[Q.Call] += W->second.size();
      }
    }
    AggregateResults.resize(AggregateQueries.size());
    for (auto [I, Q] : llvm::enumerate(AggregateQueries)) {
      AggregateResults[I].InitOK.assign(Q.Inits.size(), true);
      AggregateResults[I].InitSeen.assign(Q.Inits.size(), false);
      AggregateResults[I].InitBases.resize(Q.Inits.size());
    }
    return true;
  }

  LifetimeProofs run() {
    const CFG &Cfg = *AC.getCFG();
    llvm::BitVector Entry(NumOrigins + BaseIndex.size());
    Entry.set(NumOrigins, NumOrigins + BaseIndex.size());
    // Block-local origins do not survive a block; bases do.
    llvm::BitVector Surviving = FactMgr.getPersistentOrigins();
    Surviving.resize(NumOrigins + BaseIndex.size(), true);
    std::vector<std::optional<llvm::BitVector>> In(Cfg.getNumBlockIDs());
    In[Cfg.getEntry().getBlockID()] = std::move(Entry);
    ForwardDataflowWorklist Worklist(Cfg, AC);
    Worklist.enqueueBlock(&Cfg.getEntry());
    while (const CFGBlock *B = Worklist.dequeue()) {
      llvm::BitVector State = *In[B->getBlockID()];
      for (const Fact *F : FactMgr.getFacts(B))
        transfer(State, *F, /*Record=*/false);
      State &= Surviving;
      for (const CFGBlock *Succ : B->succs()) {
        if (!Succ)
          continue;
        std::optional<llvm::BitVector> &SuccIn = In[Succ->getBlockID()];
        if (!SuccIn) {
          SuccIn = State;
          Worklist.enqueueBlock(Succ);
        } else if (!SuccIn->subsetOf(State)) {
          *SuccIn &= State;
          Worklist.enqueueBlock(Succ);
        }
      }
    }
    // Code that is unreachable from the entry is not analyzed, so nothing is
    // proven there.
    llvm::DenseMap<const Expr *, unsigned> Pending = std::move(PendingPoints);
    for (const CFGBlock *B : Cfg) {
      if (!In[B->getBlockID()])
        continue;
      llvm::BitVector State = *In[B->getBlockID()];
      // The arguments of a call are queried in a state where the endings the
      // call itself causes are not applied, from the first one on: the state
      // the call has without them, while some of its arguments are pending.
      llvm::SmallVector<std::pair<const Expr *, llvm::BitVector>, 2> Without;
      for (const Fact *F : FactMgr.getFacts(B)) {
        for (auto &[Call, S] : Without)
          transfer(S, *F, /*Record=*/false, Call);
        llvm::SmallVector<std::pair<unsigned, const Expr *>, 4> CallEndings;
        if (auto It = Endings.find(F); It != Endings.end())
          llvm::append_range(CallEndings, It->second);
        if (auto It = Invalidations.find(F); It != Invalidations.end())
          llvm::append_range(CallEndings, It->second);
        if (!CallEndings.empty())
          for (auto [I, C] : CallEndings)
            if (const Expr *Call = C;
                Call && Pending.lookup(Call) &&
                llvm::none_of(Without,
                              [&](const auto &W) { return W.first == Call; })) {
              Without.push_back({Call, State});
              transfer(Without.back().second, *F, /*Record=*/false, Call);
            }
        transfer(State, *F, /*Record=*/true);
        if (auto It = CallPoints.find(F); It != CallPoints.end())
          for (unsigned I : It->second) {
            const CallQuery &Q = CallQueries[I];
            if (holdsLiveBorrows(Q.Site, Q.Value, *F, State)) {
              Result.Dereferences.insert(Q.Site);
              noteTrust(Q.Site, Q.Value, *F);
            } else {
              Unproven.insert(Q.Site);
            }
          }
        if (auto It = ViewPoints.find(F); It != ViewPoints.end())
          for (unsigned I : It->second) {
            const ViewQuery &Q = ViewQueries[I];
            if (!holdsLiveBorrows(Q.View, Q.Value, *F, State)) {
              Unproven.insert(Q.Site);
              continue;
            }
            noteTrust(Q.Site, Q.Value, *F);
            if (!Q.Iterator) {
              Result.Dereferences.insert(Q.Site);
              continue;
            }
            RangeResult &R = RangeResults[I];
            R.Read = true;
            for (LoanID LID : Loans.getLoans(Q.Value, F))
              R.Bases.insert(getBase(*FactMgr.getLoanMgr().getLoan(LID)));
          }
        if (auto It = IteratorPoints.find(F); It != IteratorPoints.end())
          for (unsigned I : It->second) {
            RangeResult &R = RangeResults[I];
            if (Reports.Uses.contains(
                    ViewQueries[I].Iterator->IgnoreParenImpCasts()))
              Unproven.insert(ViewQueries[I].Site);
            if (R.Alive)
              *R.Alive &= State;
            else
              R.Alive = State;
          }
        if (auto It = InitPoints.find(F); It != InitPoints.end())
          for (auto [I, J] : It->second) {
            const Expr *Init = AggregateQueries[I].Inits[J].first;
            OriginID Value = *AggregateQueries[I].Inits[J].second;
            AggregateResult &R = AggregateResults[I];
            R.InitSeen[J] = true;
            if (!holdsLiveBorrows(Init, Value, *F, State) ||
                reliesOnTrust(Value, *F)) {
              R.InitOK[J] = false;
              continue;
            }
            for (LoanID LID : Loans.getLoans(Value, F))
              if (Base B = getBase(*FactMgr.getLoanMgr().getLoan(LID)))
                R.InitBases[J].insert(B);
          }
        auto FindWithout = [&](const Expr *Call) {
          return llvm::find_if(Without,
                               [&](const auto &W) { return W.first == Call; });
        };
        if (auto It = CopyPoints.find(F); It != CopyPoints.end())
          for (unsigned I : It->second) {
            const AggregateQuery &Q = AggregateQueries[I];
            auto W = FindWithout(Q.Call);
            const llvm::BitVector &S = W == Without.end() ? State : W->second;
            AggregateResult &R = AggregateResults[I];
            if (!warnsAt(Q.Arg->getExprLoc()))
              R.Unproven = true;
            if (R.Alive)
              *R.Alive &= S;
            else
              R.Alive = S;
            if (--Pending[Q.Call] == 0 && W != Without.end())
              Without.erase(W);
          }
        auto It = ArgumentPoints.find(F);
        if (It == ArgumentPoints.end())
          continue;
        for (unsigned I : It->second) {
          const ArgumentQuery &Q = ArgumentQueries[I];
          auto W = FindWithout(Q.Call);
          const llvm::BitVector &S = W == Without.end() ? State : W->second;
          (holdsLiveBorrows(Q.Arg, Q.Value, *F, S) &&
                   !sharesBaseWithOtherArgument(Q, *F) &&
                   !reliesOnTrust(Q.Value, *F)
               ? Result.Arguments
               : UnprovenArguments)
              .insert(Q.Arg);
          if (--Pending[Q.Call] == 0 && W != Without.end())
            Without.erase(W);
        }
      }
    }
    // The accesses of a range-based for: the bases the range borrowed where
    // it was read are alive at every iteration.
    for (auto [I, Q] : llvm::enumerate(ViewQueries)) {
      const RangeResult &R = RangeResults[I];
      if (!Q.Iterator)
        continue;
      if (R.Read && R.Alive &&
          llvm::all_of(R.Bases, [&](Base B) { return isAlive(*R.Alive, B); }))
        Result.Dereferences.insert(Q.Site);
      else
        Unproven.insert(Q.Site);
    }
    // A site that appears more than once must be proven at each.
    for (const Expr *Site : Unproven)
      Result.Dereferences.erase(Site);
    for (const Expr *Arg : UnprovenArguments)
      Result.Arguments.erase(Arg);
    // A dereference relies on the annotations of at most one callee, which
    // its obligation names.
    for (auto &[Site, Callees] : Trusting)
      if (Result.Dereferences.contains(Site)) {
        if (Callees.size() > 1)
          Result.Dereferences.erase(Site);
        else if (Callees.size() == 1)
          Result.Trusting[Site] = Callees.front();
      }
    for (auto [I, Q] : llvm::enumerate(AggregateQueries)) {
      const AggregateResult &R = AggregateResults[I];
      bool Alive = R.Alive && !R.Unproven;
      auto &Inits = Result.Aggregates[Q.Arg];
      for (auto [J, Init] : llvm::enumerate(Q.Inits)) {
        bool Proven = Alive && R.InitSeen[J] && R.InitOK[J] &&
                      llvm::all_of(R.InitBases[J], [&](Base B) {
                        return isAlive(*R.Alive, B);
                      });
        Inits.push_back({Init.first, Proven});
      }
    }
    return std::move(Result);
  }

private:
  /// \returns the origin of the value of \p E: of the pointer (or view) a
  /// glvalue designates (an argument bound to a reference to a pointer, the
  /// object of an accessor of a view). The origin of a variable is only
  /// queried if it is a source of exact values (addUnaliasedVariable): an
  /// alias the analysis does not see may have changed it.
  std::optional<OriginID> getExactValue(const Expr *E) {
    bool Missing;
    OriginList *List = getExistingList(E, Missing);
    if (List && E->isGLValue())
      List = List->peelOuterOrigin();
    if (!List)
      return std::nullopt;
    OriginID Value = List->getOuterOriginID();
    if (Origins.getOrigin(Value).getDecl() && !ExactSources.contains(Value))
      return std::nullopt;
    return Value;
  }

  /// \returns the origins of \p VD, if the analysis created them. Creating
  /// them now would add origins it knows nothing about.
  OriginList *getExistingList(const VarDecl *VD) {
    if (!DeclsWithOrigins.contains(VD))
      return nullptr;
    return Origins.getOrCreateList(VD);
  }

  /// \returns the origins of \p E, if the analysis created them, or null if
  /// \p E has none. \p Missing is set if it should have some but does not.
  OriginList *getExistingList(const Expr *E, bool &Missing) {
    Missing = false;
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
    if (!Origins.hasOrigins(E))
      return nullptr;
    if (ExprsWithOrigins.contains(E))
      return Origins.getOrCreateList(E);
    // An expression naming a reference, or `this`, has the origins of what
    // it names.
    if (isa<CXXThisExpr>(E))
      if (std::optional<OriginList *> This = Origins.getThisOrigins())
        return *This;
    const ValueDecl *D = nullptr;
    if (const auto *DRE = dyn_cast<DeclRefExpr>(E))
      D = DRE->getDecl();
    else if (const auto *ME = dyn_cast<MemberExpr>(E))
      D = ME->getMemberDecl();
    if (D && DeclsWithOrigins.contains(D))
      return Origins.getOrCreateList(D);
    Missing = true;
    return nullptr;
  }

  /// \returns the object \p L borrows, if it is one whose end the analysis
  /// models: an automatic variable of the function or a subobject of one, or
  /// a temporary whose lifetime such a variable extends. A borrow of what an
  /// object owns (a container's elements, `.*` in its path) is not accepted:
  /// the analysis only sees some of the operations that invalidate it. Nor
  /// is a borrow of an object containing a union, whose members begin and end
  /// their lifetimes on assignment.
  Base getBase(const Loan &L) const {
    const AccessPath &Path = L.getAccessPath();
    if (llvm::any_of(Path.getElements(),
                     [](const PathElement &E) { return E.isInterior(); }))
      return nullptr;
    if (const ValueDecl *VD = Path.getAsValueDecl())
      return isOwnAutomaticVariable(VD, FD) &&
                     !VD->getType()->isReferenceType() &&
                     (!containsUnion(VD->getType()) ||
                      (Path.getElements().empty() &&
                       isGslOwnerType(VD->getType())))
                 ? VD
                 : nullptr;
    if (const MaterializeTemporaryExpr *MTE =
            Path.getAsMaterializeTemporaryExpr())
      return MTE->getStorageDuration() == SD_Automatic &&
                     isOwnAutomaticVariable(MTE->getExtendingDecl(), FD) &&
                     !containsUnion(MTE->getType())
                 ? MTE
                 : nullptr;
    return nullptr;
  }

  std::optional<unsigned> getBaseIndex(Base B) const {
    auto It = BaseIndex.find(B);
    if (It == BaseIndex.end())
      return std::nullopt;
    return It->second;
  }

  bool containsUnion(QualType T) const {
    const RecordDecl *RD =
        FD.getASTContext().getBaseElementType(T)->getAsRecordDecl();
    if (!RD)
      return false;
    // What an incomplete class holds is not known.
    RD = RD->getDefinition();
    if (!RD || RD->isUnion())
      return true;
    auto [It, Inserted] = HasUnion.try_emplace(RD, false);
    if (!Inserted)
      return It->second;
    bool Result = llvm::any_of(RD->fields(), [&](const FieldDecl *F) {
      return containsUnion(F->getType());
    });
    if (const auto *CRD = dyn_cast<CXXRecordDecl>(RD); CRD && !Result)
      Result = llvm::any_of(CRD->bases(), [&](const CXXBaseSpecifier &B) {
        return containsUnion(B.getType());
      });
    return HasUnion[RD] = Result;
  }

  /// \returns whether the object \p L borrows is an array, within which
  /// pointer arithmetic stays (or is a Bounds violation).
  bool borrowsArray(const Loan &L) const {
    const AccessPath &Path = L.getAccessPath();
    QualType T;
    if (!Path.getElements().empty()) {
      const PathElement &Last = Path.getElements().back();
      if (!Last.isField())
        return false;
      T = Last.getFieldDecl()->getType();
    } else if (const ValueDecl *VD = Path.getAsValueDecl()) {
      T = VD->getType();
    } else if (const MaterializeTemporaryExpr *MTE =
                   Path.getAsMaterializeTemporaryExpr()) {
      T = MTE->getType();
    }
    return !T.isNull() && T->isArrayType();
  }

  /// Records, for every base, the origins that ever hold a borrow of it, and
  /// for every origin, the bases it ever holds. An origin only gets a loan
  /// where a fact writes it, so the lattice after each such fact suffices.
  void indexHolders() {
    for (const CFGBlock *B : *AC.getCFG())
      for (const Fact *F : FactMgr.getFacts(B)) {
        if (const auto *UF = F->getAs<UseFact>())
          if (const Expr *E = UF->getUseExpr())
            UseFacts[E->IgnoreParens()].push_back(F);
        std::optional<OriginID> Written;
        if (const auto *IF = F->getAs<IssueFact>()) {
          Written = IF->getOriginID();
        } else if (const auto *OFF = F->getAs<OriginFlowFact>()) {
          Written = OFF->getDestOriginID();
          // What the analysis propagates into the result of a call: the
          // borrows of its arguments for `lifetimebound` parameters (or its
          // object), not those of `std::move` and the like.
          if (const auto *Call = dyn_cast_or_null<CallExpr>(
                  Origins.getOrigin(*Written).getExpr()))
            if (const FunctionDecl *Callee = getLifetimeBoundCallee(Call)) {
              LifetimeBoundFlows[F] = Callee;
              LifetimeBoundCall &C = LifetimeBoundCalls[Call];
              C.Callee = Callee;
              C.Sources.push_back(OFF->getSrcOriginID());
              C.Results.push_back(*Written);
            }
        }
        if (!Written)
          continue;
        for (LoanID LID : Loans.getLoans(*Written, F))
          if (Base B = getBase(*FactMgr.getLoanMgr().getLoan(LID))) {
            BaseHolders[B].insert(*Written);
            HeldBases[*Written].insert(B);
          }
        Writers[*Written].push_back(F);
      }
    if (LifetimeBoundFlows.empty())
      return;
    // The callees whose annotations what flows into each origin relies on,
    // and whether it flowed out of a call given an argument whose use the
    // analysis reports (what the call returns may then dangle, whatever it
    // borrows), flow-insensitively: propagated along the flows.
    llvm::DenseMap<OriginID, llvm::SmallVector<OriginID, 2>> Flows;
    llvm::SmallVector<OriginID> Worklist;
    for (const CFGBlock *B : *AC.getCFG())
      for (const Fact *F : FactMgr.getFacts(B))
        if (const auto *OFF = F->getAs<OriginFlowFact>()) {
          Flows[OFF->getSrcOriginID()].push_back(OFF->getDestOriginID());
          if (const FunctionDecl *Callee = LifetimeBoundFlows.lookup(F))
            if (Relies[OFF->getDestOriginID()].insert(Callee))
              Worklist.push_back(OFF->getDestOriginID());
        }
    for (const auto &[Call, C] : LifetimeBoundCalls)
      if (llvm::any_of(
              lifetimes::FunctionCallInfo(Call).Args, [&](const Expr *Arg) {
                return Reports.Uses.contains(Arg->IgnoreParenImpCasts());
              }))
        for (OriginID Result : C.Results)
          if (Tainted.insert(Result).second)
            Worklist.push_back(Result);
    while (!Worklist.empty()) {
      OriginID From = Worklist.pop_back_val();
      auto It = Flows.find(From);
      if (It == Flows.end())
        continue;
      for (OriginID To : It->second) {
        bool Changed = Tainted.contains(From) && Tainted.insert(To).second;
        if (auto R = Relies.find(From); R != Relies.end()) {
          llvm::SmallSetVector<const FunctionDecl *, 1> Callees = R->second;
          auto &Into = Relies[To];
          for (const FunctionDecl *Callee : Callees)
            Changed |= Into.insert(Callee);
        }
        if (Changed)
          Worklist.push_back(To);
      }
    }
  }

  /// \returns the callee of \p Call if the analysis propagates the borrows
  /// of an argument (or the object) into its result for a `lifetimebound`
  /// parameter (or method), declared or inferred.
  static const FunctionDecl *getLifetimeBoundCallee(const CallExpr *Call) {
    return propagatesLifetimeBound(Call) ? Call->getDirectCallee() : nullptr;
  }

  /// \returns whether a borrow \p OID holds may change or be used in a way
  /// the analysis does not see.
  bool escapesInto(OriginID OID) const {
    const Origin &O = Origins.getOrigin(OID);
    if (O.getDecl())
      return !ExactSources.contains(OID);
    return isa_and_nonnull<LambdaExpr, BlockExpr>(O.getExpr());
  }

  /// Makes the bases \p E may designate (or, unless \p EndsObject, the bases
  /// reachable through it) end where \p E is evaluated or used, by \p Call
  /// if it is given to one. \returns false if that point cannot be found.
  bool addEnding(const Expr *E, bool EndsObject, const Expr *Call) {
    bool Missing;
    OriginList *List = getExistingList(E, Missing);
    if (Missing)
      return false;
    if (!List)
      return true;
    llvm::SmallVector<std::pair<unsigned, const Expr *>> Ended;
    // What a call is given for a `lifetimebound` parameter it is trusted not
    // to end, since its own result would dangle. It may still invalidate
    // what earlier borrows of it point to (a container growing: what an
    // earlier call returned dangles), so those are not exact any more
    // (Invalidations).
    const FunctionDecl *SparedBy = nullptr;
    if (auto It = LifetimeBoundCalls.find(Call);
        Call && It != LifetimeBoundCalls.end() &&
        llvm::is_contained(It->second.Sources, List->getOuterOriginID()))
      SparedBy = It->second.Callee;
    llvm::SmallVector<std::pair<unsigned, const Expr *>> Invalidated;
    unsigned Level = 0;
    for (OriginList *L = List; L; L = L->peelOuterOrigin(), ++Level) {
      if (Level == 0 && !EndsObject)
        continue;
      auto It = HeldBases.find(L->getOuterOriginID());
      if (It == HeldBases.end())
        continue;
      if (Level == 0 && SparedBy) {
        for (Base B : It->second) {
          Spared[B].insert(SparedBy);
          Invalidated.push_back({*getBaseIndex(B), Call});
        }
        continue;
      }
      // The origins of a value given by value (a view) are those of what it
      // points to, which the callee may end as well.
      for (Base B : It->second) {
        Ended.push_back({*getBaseIndex(B), Call});
        if (Call)
          EndedByArgument[Call].push_back({E, *getBaseIndex(B)});
      }
    }
    if (Ended.empty() && Invalidated.empty())
      return true;
    // The operation happens after its operand is evaluated, so ending where
    // the operand is used, or where its value is computed, is early enough.
    llvm::SmallVector<const Fact *> Points;
    auto WriterIt = Writers.find(List->getOuterOriginID());
    if (WriterIt != Writers.end())
      Points.append(WriterIt->second);
    auto UseIt = UseFacts.find(E->IgnoreParens());
    if (UseIt != UseFacts.end())
      Points.append(UseIt->second);
    if (Points.empty())
      return false;
    for (const Fact *F : Points)
      llvm::append_range(Endings[F], Ended);
    // Invalidating where the operand is used keeps what it is computed from
    // exact until then; it is used before the call computes its result.
    llvm::ArrayRef<const Fact *> UsePoints =
        UseIt != UseFacts.end() ? llvm::ArrayRef<const Fact *>(UseIt->second)
                                : llvm::ArrayRef<const Fact *>(Points);
    for (const Fact *F : UsePoints)
      llvm::append_range(Invalidations[F], Invalidated);
    return true;
  }

  /// \returns whether the use-after-scope warning about a violation reported
  /// at \p Loc would be emitted there.
  bool warnsAt(SourceLocation Loc) const {
    return !Diags.isIgnored(diag::warn_lifetime_safety_use_after_scope, Loc) &&
           (!HasMoves ||
            !Diags.isIgnored(diag::warn_lifetime_safety_use_after_scope_moved,
                             Loc));
  }

  bool isAlive(const llvm::BitVector &State, Base B) const {
    std::optional<unsigned> I = getBaseIndex(B);
    return I && !Escaped.contains(B) && State.test(NumOrigins + *I);
  }

  /// Makes the origins that may hold a borrow of \p B not exact any more.
  void endBorrows(llvm::BitVector &State, Base B) {
    auto It = BaseHolders.find(B);
    if (It != BaseHolders.end())
      for (OriginID OID : It->second)
        State.reset(OID.Value);
  }

  /// Ends the objects the origin \p OID holds at \p F.
  void endObjectsHeld(llvm::BitVector &State, OriginID OID, const Fact &F) {
    for (LoanID LID : Loans.getLoans(OID, &F))
      if (Base B = getBase(*FactMgr.getLoanMgr().getLoan(LID))) {
        endBorrows(State, B);
        State.reset(NumOrigins + *getBaseIndex(B));
      }
  }

  /// Ends, where \p Call copies the local aggregate \p VD that \p Ref
  /// names, what the pointers its fields are initialized with may point to.
  void addAggregateEnding(const DeclRefExpr *Ref, const VarDecl &VD,
                          const Expr *Call) {
    llvm::SmallVector<const Expr *, 2> Inits;
    if (!collectPointerInits(getInitList(VD.getInit()), FD.getASTContext(),
                             Inits))
      return;
    llvm::SmallVector<std::pair<unsigned, const Expr *>> Ended;
    for (const Expr *Init : Inits) {
      bool Missing;
      OriginList *List = getExistingList(Init, Missing);
      if (!List)
        continue;
      auto It = HeldBases.find(List->getOuterOriginID());
      if (It == HeldBases.end())
        continue;
      for (Base B : It->second) {
        Ended.push_back({*getBaseIndex(B), Call});
        EndedByArgument[Call].push_back({Ref, *getBaseIndex(B)});
      }
    }
    if (Ended.empty())
      return;
    bool Missing;
    OriginList *RefList = getExistingList(Ref, Missing);
    auto W =
        RefList ? Writers.find(RefList->getOuterOriginID()) : Writers.end();
    // Without a point to end them at, they may end anywhere.
    if (W == Writers.end()) {
      for (auto [I, C] : Ended)
        Escaped.insert(Bases[I]);
      return;
    }
    for (const Fact *F : W->second)
      llvm::append_range(Endings[F], Ended);
  }

  /// \returns whether what the origin \p Value holds at \p F relies on the
  /// annotations of a callee: it flowed out of a call's result, or a call
  /// was trusted not to end what it borrows.
  bool reliesOnTrust(OriginID Value, const Fact &F) const {
    if (Relies.count(Value) || Tainted.contains(Value))
      return true;
    for (LoanID LID : Loans.getLoans(Value, &F))
      if (Base B = getBase(*FactMgr.getLoanMgr().getLoan(LID)))
        if (Spared.count(B))
          return true;
    return false;
  }

  /// Notes the callees whose annotations the proof of the dereference
  /// \p Site, whose pointer has the origin \p Value at \p F, relies on.
  void noteTrust(const Expr *Site, OriginID Value, const Fact &F) {
    // What a call given a reported use returns is not proven.
    if (Tainted.contains(Value))
      Unproven.insert(Site);
    auto &Callees = Trusting[Site];
    if (auto It = Relies.find(Value); It != Relies.end())
      for (const FunctionDecl *Callee : It->second)
        Callees.insert(Callee);
    for (LoanID LID : Loans.getLoans(Value, &F))
      if (Base B = getBase(*FactMgr.getLoanMgr().getLoan(LID)))
        if (auto It = Spared.find(B); It != Spared.end())
          for (const FunctionDecl *Callee : It->second)
            Callees.insert(Callee);
  }

  bool isProven(const Query &Q, const Fact &F,
                const llvm::BitVector &State) const {
    return !Reports.Uses.contains(Q.Variable) &&
           holdsLiveBorrows(Q.Site, Q.Value, F, State);
  }

  /// \returns whether every value the origin \p Value of what \p Use uses
  /// may hold at \p F is a borrow of a live base the analysis would warn
  /// about, and it reports no violation about them nor the use.
  bool holdsLiveBorrows(const Expr *Use, OriginID Value, const Fact &F,
                        const llvm::BitVector &State) const {
    if (!State.test(Value.Value))
      return false;
    if (Reports.Uses.contains(Use->IgnoreParenImpCasts()) ||
        !warnsAt(Use->getExprLoc()))
      return false;
    LoanSet Held = Loans.getLoans(Value, &F);
    if (Held.isEmpty())
      return false;
    for (LoanID LID : Held) {
      const Loan &L = *FactMgr.getLoanMgr().getLoan(LID);
      const Expr *Borrow = L.getIssueExpr();
      Base B = getBase(L);
      if (!B || !isAlive(State, B) || !Borrow ||
          Reports.Borrows.contains(Borrow) || !warnsAt(Borrow->getExprLoc()))
        return false;
    }
    return true;
  }

  /// \returns whether the argument of \p Q may designate an object that the
  /// call may also end through another of its arguments, or its object: the
  /// callee could end it before using the argument.
  bool sharesBaseWithOtherArgument(const ArgumentQuery &Q,
                                   const Fact &F) const {
    auto It = EndedByArgument.find(Q.Call);
    if (It == EndedByArgument.end())
      return false;
    for (LoanID LID : Loans.getLoans(Q.Value, &F))
      if (Base B = getBase(*FactMgr.getLoanMgr().getLoan(LID)))
        if (std::optional<unsigned> Index = getBaseIndex(B))
          for (auto [E, Ended] : It->second)
            if (E != Q.Arg && Ended == *Index)
              return true;
    return false;
  }

  /// \returns whether every loan \p OID holds at \p F borrows an array.
  bool holdsOnlyArrays(OriginID OID, const Fact &F) const {
    return llvm::all_of(Loans.getLoans(OID, &F), [&](LoanID LID) {
      return borrowsArray(*FactMgr.getLoanMgr().getLoan(LID));
    });
  }

  /// Applies \p F to \p State, without the endings \p Excluded causes.
  void transfer(llvm::BitVector &State, const Fact &F, bool Record,
                const Expr *Excluded = nullptr) {
    applyEndings(State, F, Excluded);
    switch (F.getKind()) {
    case Fact::Kind::Issue: {
      const auto &IF = *F.getAs<IssueFact>();
      Base B = getBase(*FactMgr.getLoanMgr().getLoan(IF.getLoanID()));
      State[IF.getOriginID().Value] = B && isAlive(State, B);
      return;
    }
    case Fact::Kind::OriginFlow: {
      const auto &OFF = *F.getAs<OriginFlowFact>();
      OriginID Dest = OFF.getDestOriginID(), Src = OFF.getSrcOriginID();
      const Expr *DestExpr = Origins.getOrigin(Dest).getExpr();
      if (Record)
        if (const auto *Load = dyn_cast_or_null<ImplicitCastExpr>(DestExpr)) {
          auto It = Queries.find(Load);
          if (It != Queries.end() && It->second.Value == Src) {
            if (isProven(It->second, F, State)) {
              Result.Dereferences.insert(It->second.Site);
              noteTrust(It->second.Site, It->second.Value, F);
            } else {
              Unproven.insert(It->second.Site);
            }
          }
        }
      // Pointer arithmetic keeps a pointer to the same storage only within
      // an array; leaving it is a Bounds violation. `p++` and `p += n` change
      // `p` itself, the analysis only flows its value into the result.
      bool Arithmetic = isPointerArithmetic(DestExpr);
      bool StaysInArray = !Arithmetic || holdsOnlyArrays(Src, F);
      if (!StaysInArray && ExactSources.contains(Src))
        if (const auto *UO = dyn_cast<UnaryOperator>(DestExpr);
            (UO && UO->isIncrementDecrementOp()) ||
            isa<CompoundAssignOperator>(DestExpr))
          State.reset(Src.Value);
      State[Dest.Value] =
          State.test(Src.Value) && isExactSource(Src) &&
          (isExactDestination(Dest) || LifetimeBoundFlows.count(&F)) &&
          StaysInArray && (OFF.getKillDest() || State.test(Dest.Value));
      return;
    }
    case Fact::Kind::KillOrigin:
      State.reset(F.getAs<KillOriginFact>()->getKilledOrigin().Value);
      return;
    case Fact::Kind::Expire: {
      const auto &EF = *F.getAs<ExpireFact>();
      if (std::optional<OriginID> OID = EF.getOriginID())
        State.reset(OID->Value);
      const AccessPath &Path = EF.getAccessPath();
      if (const ValueDecl *VD = Path.getAsValueDecl())
        endBorrows(State, VD);
      else if (const MaterializeTemporaryExpr *MTE =
                   Path.getAsMaterializeTemporaryExpr())
        endBorrows(State, MTE);
      return;
    }
    case Fact::Kind::InvalidateOrigin:
      // `delete`, a destructor call, or an operation invalidating a
      // container: the objects the origin borrows may have ended.
      endObjectsHeld(
          State, F.getAs<InvalidateOriginFact>()->getInvalidatedOrigin(), F);
      return;
    case Fact::Kind::Use:
    case Fact::Kind::MovedOrigin:
    case Fact::Kind::TestPoint:
    case Fact::Kind::OriginEscapes:
      return;
    }
  }

  void applyEndings(llvm::BitVector &State, const Fact &F,
                    const Expr *Excluded) {
    if (auto It = Invalidations.find(&F); It != Invalidations.end())
      for (auto [I, Call] : It->second) {
        if (Excluded && Call == Excluded)
          continue;
        // The base stays alive, and so does what the call is given and
        // returns; every other borrow of it, made before, is not exact.
        const LifetimeBoundCall &C = LifetimeBoundCalls.find(Call)->second;
        auto Holders = BaseHolders.find(Bases[I]);
        if (Holders != BaseHolders.end())
          for (OriginID OID : Holders->second)
            if (!llvm::is_contained(C.Sources, OID) &&
                !llvm::is_contained(C.Results, OID))
              State.reset(OID.Value);
      }
    auto It = Endings.find(&F);
    if (It == Endings.end())
      return;
    for (auto [I, Call] : It->second) {
      if (Excluded && Call == Excluded)
        continue;
      State.reset(NumOrigins + I);
      endBorrows(State, Bases[I]);
    }
  }

  /// \returns whether a value flowing out of \p OID is exact if \p OID is.
  /// An origin of a variable is only if it is the value of an unaliased local
  /// pointer or what a reference variable refers to: another level of a
  /// variable (what a `T **` points to) may have changed through an alias the
  /// analysis does not see.
  bool isExactSource(OriginID OID) const {
    if (Origins.getOrigin(OID).getDecl())
      return ExactSources.contains(OID);
    return true;
  }

  /// \returns whether a value flowing into \p OID is exact if its source is.
  /// What a call returns is not: the flow from its arguments models a
  /// lifetimebound contract, an upper bound on the lifetime of the result.
  /// A view that a copy, or a constructor of the standard library, makes
  /// views exactly what it is given (constructsViewExactly).
  bool isExactDestination(OriginID OID) const {
    const Expr *E = Origins.getOrigin(OID).getExpr();
    if (const auto *CCE = dyn_cast_or_null<CXXConstructExpr>(E))
      return constructsViewExactly(CCE->getConstructor());
    return !isa_and_nonnull<CallExpr, CXXConstructExpr, CXXNewExpr, LambdaExpr,
                            BlockExpr, CXXStdInitializerListExpr>(E);
  }

  const FunctionDecl &FD;
  AnalysisDeclContext &AC;
  const DiagnosticsEngine &Diags;
  FactManager &FactMgr;
  const LoanPropagationAnalysis &Loans;
  OriginManager &Origins;
  const ReportRecorder &Reports;
  /// Whether the function moves from anything, in which case a
  /// use-after-scope may be reported with the warning about moved storage.
  bool HasMoves;
  unsigned NumOrigins;
  /// The declarations and expressions the analysis created origins for.
  llvm::DenseSet<const ValueDecl *> DeclsWithOrigins;
  llvm::DenseSet<const Expr *> ExprsWithOrigins;
  /// The outer origins of the unaliased local pointers and of the reference
  /// variables.
  llvm::DenseSet<OriginID> ExactSources;
  /// The bases, numbered after the origins in the state.
  llvm::DenseMap<Base, unsigned> BaseIndex;
  llvm::SmallVector<Base> Bases;
  llvm::DenseMap<Base, llvm::SmallSetVector<OriginID, 4>> BaseHolders;
  llvm::DenseMap<OriginID, llvm::SmallSetVector<Base, 2>> HeldBases;
  /// The facts that write each origin.
  llvm::DenseMap<OriginID, llvm::SmallVector<const Fact *, 1>> Writers;
  /// The use facts of each expression.
  llvm::DenseMap<const Expr *, llvm::SmallVector<const Fact *, 1>> UseFacts;
  /// The bases each call may end through each of its arguments (or its
  /// object).
  llvm::DenseMap<const Expr *,
                 llvm::SmallVector<std::pair<const Expr *, unsigned>, 2>>
      EndedByArgument;
  /// The bases that end at each fact, and the call ending them, if any.
  llvm::DenseMap<const Fact *,
                 llvm::SmallVector<std::pair<unsigned, const Expr *>, 2>>
      Endings;
  /// The bases that may end anywhere.
  llvm::DenseSet<Base> Escaped;
  mutable llvm::DenseMap<const RecordDecl *, bool> HasUnion;
  llvm::DenseMap<const Expr *, Query> Queries;
  llvm::SmallVector<CallQuery> CallQueries;
  /// The call queries answered at each fact: where the call computes its
  /// result.
  llvm::DenseMap<const Fact *, llvm::SmallVector<unsigned, 1>> CallPoints;
  llvm::SmallVector<ViewQuery> ViewQueries;
  /// The view queries answered at each fact: where the access uses the view
  /// (or the range-based for reads it), and where a range-based for uses
  /// its iterator.
  llvm::DenseMap<const Fact *, llvm::SmallVector<unsigned, 1>> ViewPoints;
  llvm::DenseMap<const Fact *, llvm::SmallVector<unsigned, 1>> IteratorPoints;
  struct RangeResult {
    /// Whether the range was read with live borrows (the bases they borrow),
    /// and the state where the iterator is used, intersected over the places
    /// it is.
    bool Read = false;
    llvm::SmallSetVector<Base, 2> Bases;
    std::optional<llvm::BitVector> Alive;
  };
  std::vector<RangeResult> RangeResults;
  llvm::SmallVector<AggregateQuery> AggregateQueries;
  /// Where the pointers of each aggregate query (query, pointer) are
  /// computed, and where its call copies the variable.
  llvm::DenseMap<const Fact *,
                 llvm::SmallVector<std::pair<unsigned, unsigned>, 1>>
      InitPoints;
  llvm::DenseMap<const Fact *, llvm::SmallVector<unsigned, 1>> CopyPoints;
  struct AggregateResult {
    /// For each pointer: whether it held live borrows wherever computed,
    /// whether it is computed anywhere, and the bases it borrowed.
    std::vector<bool> InitOK, InitSeen;
    std::vector<llvm::SmallSetVector<Base, 2>> InitBases;
    /// The state where the call copies the variable, intersected over the
    /// places it does.
    std::optional<llvm::BitVector> Alive;
    bool Unproven = false;
  };
  std::vector<AggregateResult> AggregateResults;
  /// The flows into the result of a call, and its callee.
  llvm::DenseMap<const Fact *, const FunctionDecl *> LifetimeBoundFlows;
  /// A call whose result the analysis propagates borrows of `lifetimebound`
  /// arguments into: its callee, the origins flowing into its result, and
  /// those of its result.
  struct LifetimeBoundCall {
    const FunctionDecl *Callee = nullptr;
    llvm::SmallVector<OriginID, 2> Sources;
    llvm::SmallVector<OriginID, 1> Results;
  };
  llvm::DenseMap<const Expr *, LifetimeBoundCall> LifetimeBoundCalls;
  /// The bases whose earlier borrows a call sparing them (see addEnding)
  /// invalidates at each fact, and the call.
  llvm::DenseMap<const Fact *,
                 llvm::SmallVector<std::pair<unsigned, const Expr *>, 1>>
      Invalidations;
  /// The origins that flowed out of a call given an argument whose use the
  /// analysis reports.
  llvm::DenseSet<OriginID> Tainted;
  /// The callees whose annotations what each origin holds relies on.
  llvm::DenseMap<OriginID, llvm::SmallSetVector<const FunctionDecl *, 1>>
      Relies;
  /// The callees trusted not to end each base.
  llvm::DenseMap<Base, llvm::SmallSetVector<const FunctionDecl *, 1>> Spared;
  /// The callees the proof of each dereference relies on.
  llvm::MapVector<const Expr *, llvm::SmallSetVector<const FunctionDecl *, 1>>
      Trusting;
  llvm::SmallVector<ArgumentQuery> ArgumentQueries;
  /// The argument queries answered at each fact: where the argument is used.
  llvm::DenseMap<const Fact *, llvm::SmallVector<unsigned, 1>> ArgumentPoints;
  /// The number of points at which the arguments of each call are queried.
  llvm::DenseMap<const Expr *, unsigned> PendingPoints;
  LifetimeProofs Result;
  llvm::DenseSet<const Expr *> Unproven;
  llvm::DenseSet<const Expr *> UnprovenArguments;
};

/// \returns whether \p Arg may be a borrow of the automatic storage of
/// \p FD: it takes an address, or names a local variable (a pointer or an
/// array), possibly through arithmetic or a conditional.
bool mayBorrowLocal(const Expr *Arg, const FunctionDecl &FD) {
  Arg = Arg->IgnoreParenCasts();
  if (const auto *MTE = dyn_cast<MaterializeTemporaryExpr>(Arg))
    Arg = MTE->getSubExpr()->IgnoreParenCasts();
  if (const auto *UO = dyn_cast<UnaryOperator>(Arg))
    return UO->getOpcode() == UO_AddrOf;
  if (const auto *DRE = dyn_cast<DeclRefExpr>(Arg))
    return isOwnAutomaticVariable(DRE->getDecl(), FD) &&
           !isa<ParmVarDecl>(DRE->getDecl());
  if (const auto *ME = dyn_cast<MemberExpr>(Arg); ME && !ME->isArrow())
    return mayBorrowLocal(ME->getBase(), FD);
  if (const auto *ASE = dyn_cast<ArraySubscriptExpr>(Arg))
    return mayBorrowLocal(ASE->getBase(), FD);
  if (const auto *CO = dyn_cast<AbstractConditionalOperator>(Arg))
    return mayBorrowLocal(CO->getTrueExpr(), FD) ||
           mayBorrowLocal(CO->getFalseExpr(), FD);
  if (const auto *BO = dyn_cast<BinaryOperator>(Arg))
    return BO->isAdditiveOp() && (mayBorrowLocal(BO->getLHS(), FD) ||
                                  mayBorrowLocal(BO->getRHS(), FD));
  return false;
}

} // namespace

std::vector<ObjectEnding> ssaf::findEndings(const FunctionDecl &FD) {
  std::vector<ObjectEnding> Result;
  if (!FD.doesThisDeclarationHaveABody())
    return Result;
  FunctionScanner Scanner(FD);
  Scanner.TraverseDecl(&FD);
  for (const FunctionScanner::Ending &E : Scanner.Endings) {
    // A copy, or an object a const method is called on, may still hold
    // pointers to what it was made from.
    if (E.ByValue || (E.IsObject && !E.EndsObject)) {
      QualType T = E.Object->getType();
      if (E.IsObject && T->isPointerType())
        T = T->getPointeeType();
      llvm::SmallPtrSet<const RecordDecl *, 4> Visited;
      if (!mayHoldPointers(T, FD.getASTContext(), Visited))
        continue;
    } else if (!E.EndsObject) {
      continue;
    }
    Result.push_back({E.Object, E.Call});
  }
  for (const Expr *E : Scanner.Deletions)
    Result.push_back({E});
  return Result;
}

namespace {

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

const LifetimeProofs &LifetimeSafetyModel::findProven(
    const FunctionDecl &FD, const DereferenceSites &Sites,
    llvm::ArrayRef<std::pair<const Expr *, const Expr *>> Arguments) {
  auto [It, Inserted] = Proven.try_emplace(&FD);
  if (!Inserted || (Sites.empty() && Arguments.empty()) || !semaAnalyzes(FD))
    return It->second;

  // By-value arguments of class type are proven by the pointers their
  // fields are initialized with, by a braced list or a local variable.
  struct Aggregate {
    const Expr *Call;
    const Expr *Arg;
    const DeclRefExpr *Ref;
    llvm::SmallVector<const Expr *, 2> Inits;
  };
  llvm::SmallVector<Aggregate> Aggregates;
  llvm::SmallVector<std::pair<const Expr *, const Expr *>> Args;
  for (auto [Call, Arg] : Arguments) {
    // A view is proven as a pointer is; one that is an aggregate also by
    // the pointers its fields are initialized with, as below.
    if (isViewType(Arg->getType()))
      Args.push_back({Call, Arg});
    if (Arg->getType()->isRecordType()) {
      Aggregate A{Call, Arg, nullptr, {}};
      const InitListExpr *ILE = getInitList(Arg);
      if (!ILE)
        if ((A.Ref = getCopiedVariable(Arg)))
          if (const auto *VD = dyn_cast<VarDecl>(A.Ref->getDecl());
              VD && isLocalAggregate(VD, FD))
            ILE = getInitList(VD->getInit());
      if (ILE && collectPointerInits(ILE, Ctx, A.Inits) && !A.Inits.empty())
        Aggregates.push_back(std::move(A));
      continue;
    }
    if (mayBorrowLocal(Arg, FD))
      Args.push_back({Call, Arg});
  }

  // Only dereferences of local pointer variables, or of what a call
  // returns, and accesses through views may be proven; look for them before
  // building anything.
  llvm::SmallVector<std::pair<const Expr *, const ImplicitCastExpr *>>
      Candidates;
  llvm::SmallVector<std::pair<const Expr *, const Expr *>> CallCandidates;
  llvm::SmallVector<std::pair<const Expr *, const Expr *>> ViewCandidates;
  for (auto [Site, Pointer] : Sites) {
    if (isViewType(Pointer->getType()))
      ViewCandidates.push_back({Site, Pointer});
    else if (const ImplicitCastExpr *Load = getVariableLoad(Pointer);
             Load && isLocalPointer(getLoadedVariable(Load), FD))
      Candidates.push_back({Site, Load});
    else if (const auto *Call = dyn_cast<CallExpr>(stripTemporaries(Pointer));
             Call && Call->getType()->isPointerType() &&
             propagatesLifetimeBound(Call))
      CallCandidates.push_back({Site, Call});
  }
  if (Candidates.empty() && CallCandidates.empty() && ViewCandidates.empty() &&
      Args.empty() && Aggregates.empty())
    return It->second;

  FunctionScanner Scanner(FD);
  Scanner.TraverseDecl(&FD);
  if (Scanner.Refused)
    return It->second;
  llvm::erase_if(Candidates, [&](const auto &Candidate) {
    return !Scanner.Pointers.lookup(getLoadedVariable(Candidate.second));
  });
  llvm::erase_if(Aggregates, [&](const Aggregate &A) {
    return A.Ref && !Scanner.Aggregates.lookup(cast<VarDecl>(A.Ref->getDecl()));
  });
  if (Candidates.empty() && CallCandidates.empty() && ViewCandidates.empty() &&
      Args.empty() && Aggregates.empty())
    return It->second;

  const LangOptions &LangOpts = Ctx.getLangOpts();
  AnalysisDeclContext AC(/*ADCMgr=*/nullptr, &FD);
  setSemaCFGBuildOptions(AC.getCFGBuildOptions(),
                         LangOpts.EnableLifetimeSafetyTUAnalysis);
  // What the run says about annotations is kept for checkNoEscape and
  // checkLifetimeBound.
  std::optional<AnnotationReports> &Reported = Annotations[&FD];
  if (!AC.getCFG())
    return It->second;

  const DiagnosticsEngine &Diags = Ctx.getDiagnostics();
  ReportRecorder Reports;
  LifetimeSafetyAnalysis Analysis(AC, &Reports,
                                  getLifetimeSafetyOpts(Diags, LangOpts, &FD));
  Analysis.run();
  // It skips functions with large CFGs.
  if (!Analysis.hasRun())
    return It->second;
  Reported = AnnotationReports{Reports.NoEscapeViolations,
                               Reports.LifetimeBoundViolations,
                               Reports.ReturnsUnannotated};

  ExactOriginAnalysis Exact(FD, AC, Analysis, Reports,
                            Analysis.getFactManager().hasMovedOriginFacts());
  for (auto [VD, Unaliased] : Scanner.Pointers)
    if (Unaliased)
      Exact.addUnaliasedVariable(VD);
  for (auto [Site, Load] : Candidates)
    Exact.addQuery(Site, Load);
  for (auto [Site, Call] : CallCandidates)
    Exact.addCallQuery(Site, Call);
  for (auto [Site, View] : ViewCandidates)
    Exact.addViewQuery(Site, View);
  for (auto [Call, Arg] : Args)
    Exact.addArgumentQuery(Call, Arg);
  for (const Aggregate &A : Aggregates) {
    if (A.Ref) {
      Exact.addAggregateQuery(A.Call, A.Arg, A.Ref, A.Inits);
      continue;
    }
    for (const Expr *Init : A.Inits)
      Exact.addArgumentQuery(A.Call, Init, /*AtWriters=*/true);
  }
  if (Exact.hasQueries() && Exact.prepare(Scanner))
    It->second = Exact.run();
  // The pointers a braced list initializes are queried as arguments.
  for (const Aggregate &A : Aggregates) {
    if (A.Ref)
      continue;
    auto &Inits = It->second.Aggregates[A.Arg];
    for (const Expr *Init : A.Inits)
      Inits.push_back({Init, It->second.Arguments.contains(Init)});
  }
  return It->second;
}

const std::optional<LifetimeSafetyModel::AnnotationReports> &
LifetimeSafetyModel::getAnnotationReports(const FunctionDecl &FD) {
  auto [It, Inserted] = Annotations.try_emplace(&FD);
  if (!Inserted)
    return It->second;
  const DiagnosticsEngine &Diags = Ctx.getDiagnostics();
  const LangOptions &LangOpts = Ctx.getLangOpts();
  AnalysisDeclContext AC(/*ADCMgr=*/nullptr, &FD);
  setSemaCFGBuildOptions(AC.getCFGBuildOptions(),
                         LangOpts.EnableLifetimeSafetyTUAnalysis);
  if (!AC.getCFG())
    return It->second;
  ReportRecorder Reports;
  LifetimeSafetyAnalysis Analysis(AC, &Reports,
                                  getLifetimeSafetyOpts(Diags, LangOpts, &FD));
  Analysis.run();
  // It skips functions with large CFGs.
  if (Analysis.hasRun())
    It->second = AnnotationReports{std::move(Reports.NoEscapeViolations),
                                   std::move(Reports.LifetimeBoundViolations),
                                   Reports.ReturnsUnannotated};
  return It->second;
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
