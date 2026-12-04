//===- UnsafetyScoreNonNull.cpp -------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// A forward must-analysis over the CFG of one function: which pointers (and
// standard smart pointers) are non-null at each point. It tracks places:
//
//  - Automatic variables that are only read, or assigned by a full
//    expression (smart pointers: only observed, or assigned by a full
//    expression), so neither aliasing nor the order of evaluation within an
//    expression has to be considered. Only assignments change them.
//
//  - Values in memory: a variable whose address may be known elsewhere (a
//    global, a static, an aliased local, what a reference designates), or a
//    chain of fields of one (`v.a.b`, `p->a`, `this->a->b`). Anything that
//    may write memory forgets them: any call but a few known not to write
//    memory, a destructor, an inline assembly statement, an atomic or
//    volatile access (another thread or a handler may have written; the
//    analysis is sound for programs without data races), or a store that
//    may overlap them. Assigning one a non-null value (a store, assigning or
//    resetting a smart pointer) makes it known to be non-null. A store to a
//    field only overlaps the places whose
//    chain has a field of its type (unless it is a union member, a
//    reference, or of class or array type, which may contain other fields);
//    one to a variable, the places rooted at it; any other store (through a
//    pointer, say) every place, unless its type cannot designate a pointer
//    under the aliasing rules (an `int` cannot). Without them
//    (-fno-strict-aliasing), any store but to a tracked local variable
//    overlaps every place. A pointer a reference designates may be in any
//    field or variable. They are not
//    tracked in a coroutine, which may be suspended, nor where automatic
//    reference counting releases objects where the CFG does not show it.
//
// The CFG has no exception edges: catch handlers are not reachable from the
// entry, so they are analyzed as if reached in any state, and what follows a
// try block is joined with them.
//
//===----------------------------------------------------------------------===//

#include "UnsafetyScoreNonNull.h"
#include "UnsafetyScoreLibrary.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/DynamicRecursiveASTVisitor.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/ExprObjC.h"
#include "clang/AST/StmtCXX.h"
#include "clang/AST/StmtObjC.h"
#include "clang/Analysis/Analyses/PostOrderCFGView.h"
#include "clang/Analysis/CFG.h"
#include "clang/Analysis/FlowSensitive/DataflowWorklist.h"
#include "clang/Basic/Builtins.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/SetVector.h"
#include <map>
#include <optional>
#include <vector>

using namespace clang;
using namespace ssaf;

namespace {

/// \returns whether \p RD is a standard smart pointer whose dereference the
/// library model charges a Null obligation (getLibraryPrecondition), and
/// that holds a raw pointer: a `std::unique_ptr` whose deleter names another
/// `pointer` type holds an object whose operations may run any code.
bool isSmartPointer(const CXXRecordDecl *RD) {
  StringRef Class = getStdClassName(RD);
  if (Class == "shared_ptr")
    return true;
  if (Class != "unique_ptr")
    return false;
  for (const NamedDecl *D :
       RD->lookup(&RD->getASTContext().Idents.get("pointer")))
    if (const auto *Pointer = dyn_cast<TypedefNameDecl>(D))
      return Pointer->getUnderlyingType()->isPointerType();
  return true;
}

bool isSmartPointer(QualType T) {
  return isSmartPointer(T->getAsCXXRecordDecl());
}

/// \returns whether \p MD, a member function of a standard smart pointer,
/// tells whether it is null or dereferences it, without changing anything:
/// `get`, `operator bool`, `operator*`, `operator->`, `operator[]`.
bool isSmartPointerObserver(const CXXMethodDecl *MD) {
  if (!MD || !isSmartPointer(MD->getParent()))
    return false;
  if (const auto *Conversion = dyn_cast<CXXConversionDecl>(MD))
    return Conversion->getConversionType()->isBooleanType();
  if (MD->getIdentifier())
    return MD->getName() == "get";
  return llvm::is_contained({OO_Star, OO_Arrow, OO_Subscript},
                            MD->getOverloadedOperator());
}

/// \returns whether \p Call is a comparison of standard smart pointers (or of
/// one with `nullptr`) by the library.
bool isSmartPointerComparison(const CXXOperatorCallExpr *Call) {
  const FunctionDecl *FD = Call->getDirectCallee();
  return FD && FD->isInStdNamespace() &&
         llvm::is_contained({OO_EqualEqual, OO_ExclaimEqual},
                            Call->getOperator()) &&
         llvm::any_of(Call->arguments(), [](const Expr *Arg) {
           return isSmartPointer(Arg->getType());
         });
}

/// \returns whether \p Op, as `p != nullptr` in C++20, is rewritten to a
/// comparison of standard smart pointers by the library.
bool isSmartPointerComparison(const CXXRewrittenBinaryOperator *Op) {
  const Expr *E = Op->getSemanticForm()->IgnoreImplicit();
  if (const auto *Not = dyn_cast<UnaryOperator>(E);
      Not && Not->getOpcode() == UO_LNot)
    E = Not->getSubExpr()->IgnoreImplicit();
  const auto *Call = dyn_cast<CXXOperatorCallExpr>(E);
  return Call && isSmartPointerComparison(Call);
}

/// \returns \p E without parentheses and qualification conversions.
const Expr *ignoreParenNoOpCasts(const Expr *E) {
  while (true) {
    E = E->IgnoreParens();
    const auto *ICE = dyn_cast<ImplicitCastExpr>(E);
    if (!ICE || ICE->getCastKind() != CK_NoOp)
      return E;
    E = ICE->getSubExpr();
  }
}

/// \returns whether a store of type \p T may change a pointer: what it
/// writes is not an object whose type the aliasing rules forbid to access a
/// pointer through (an integer, a floating-point value, an enumeration, a
/// member pointer); character types and `std::byte` may access anything.
bool mayStorePointer(QualType T) {
  T = T.getCanonicalType().getUnqualifiedType();
  if (const auto *AT = T->getAs<AtomicType>())
    T = AT->getValueType().getCanonicalType();
  if (T->isEnumeralType())
    return T->isStdByteType();
  if (T->isAnyCharacterType())
    return true;
  return !(T->isArithmeticType() || T->isMemberPointerType() ||
           T->isNullPtrType() || T->isComplexType());
}

/// Finds the automatic object pointers whose every reference reads them or is
/// the left-hand side of an assignment that is a full expression, and the
/// automatic standard smart pointers whose every reference observes them (or
/// is the left-hand side of an assignment that is a full expression). Any
/// other reference (taking the address, binding a reference, capturing,
/// incrementing, assigning within a larger expression, calling `reset`)
/// disqualifies the variable.
class TrackableVariableFinder : public ConstDynamicRecursiveASTVisitor {
public:
  /// The candidate variables, mapped to whether they can be tracked.
  llvm::MapVector<const VarDecl *, bool> Variables;
  /// The assignments (built-in or overloaded) and member calls that are
  /// full expressions, whose order of evaluation with respect to other code
  /// the CFG shows.
  llvm::DenseSet<const Expr *> FullExpressions;

  bool VisitDeclRefExpr(const DeclRefExpr *DRE) override {
    const auto *VD = dyn_cast<VarDecl>(DRE->getDecl());
    if (!VD || !VD->hasLocalStorage() ||
        !(VD->getType()->isObjectPointerType() ||
          isSmartPointer(VD->getType())) ||
        VD->getType().isVolatileQualified())
      return true;
    bool &Trackable = Variables.try_emplace(VD, true).first->second;
    // A lambda or block body may change the variable behind our back.
    if (DRE->refersToEnclosingVariableOrCapture() || !Allowed.contains(DRE))
      Trackable = false;
    return true;
  }

  bool VisitImplicitCastExpr(const ImplicitCastExpr *ICE) override {
    if (ICE->getCastKind() == CK_LValueToRValue)
      allow(ICE->getSubExpr());
    return true;
  }

  bool VisitBinaryOperator(const BinaryOperator *BO) override {
    if (BO->getOpcode() == BO_Assign && FullExpressions.contains(BO))
      allow(BO->getLHS());
    return true;
  }

  bool VisitCXXMemberCallExpr(const CXXMemberCallExpr *Call) override {
    if (isSmartPointerObserver(Call->getMethodDecl()))
      allowObject(Call->getImplicitObjectArgument());
    return true;
  }

  bool VisitCXXOperatorCallExpr(const CXXOperatorCallExpr *Call) override {
    const auto *MD = dyn_cast_or_null<CXXMethodDecl>(Call->getDirectCallee());
    if (Call->getNumArgs() == 0)
      return true;
    if (isSmartPointerObserver(MD) ||
        (Call->getOperator() == OO_Equal && FullExpressions.contains(Call) &&
         MD && isSmartPointer(MD->getParent())))
      allowObject(Call->getArg(0));
    else if (isSmartPointerComparison(Call))
      llvm::for_each(Call->arguments(),
                     [this](const Expr *Arg) { allowObject(Arg); });
    return true;
  }

  // Without visiting implicit code, only the operands of a rewritten
  // comparison are visited, not the call of the operator it uses.
  bool VisitCXXRewrittenBinaryOperator(
      const CXXRewrittenBinaryOperator *Op) override {
    if (isSmartPointerComparison(Op)) {
      allowObject(Op->getDecomposedForm().LHS);
      allowObject(Op->getDecomposedForm().RHS);
    }
    return true;
  }

  // Parents are visited before their children, so the full expressions are
  // known when their assignments are reached.
  bool VisitCompoundStmt(const CompoundStmt *CS) override {
    for (const Stmt *S : CS->body())
      markFullExpression(S);
    return true;
  }
  bool VisitForStmt(const ForStmt *S) override {
    markFullExpression(S->getInit());
    markFullExpression(S->getInc());
    return true;
  }
  bool VisitLabelStmt(const LabelStmt *S) override {
    markFullExpression(S->getSubStmt());
    return true;
  }
  bool VisitSwitchCase(const SwitchCase *S) override {
    markFullExpression(S->getSubStmt());
    return true;
  }

private:
  void markFullExpression(const Stmt *S) {
    const auto *E = dyn_cast_or_null<Expr>(S);
    if (!E)
      return;
    E = E->IgnoreParens();
    if (const auto *Cleanups = dyn_cast<ExprWithCleanups>(E))
      E = Cleanups->getSubExpr()->IgnoreParens();
    if (const auto *Call = dyn_cast<CXXOperatorCallExpr>(E);
        Call && Call->getOperator() == OO_Equal) {
      FullExpressions.insert(Call);
      return;
    }
    if (isa<CXXMemberCallExpr>(E)) {
      FullExpressions.insert(E);
      return;
    }
    const auto *BO = dyn_cast<BinaryOperator>(E);
    if (!BO)
      return;
    if (BO->getOpcode() == BO_Comma) {
      markFullExpression(BO->getLHS());
      markFullExpression(BO->getRHS());
    } else if (BO->getOpcode() == BO_Assign) {
      FullExpressions.insert(BO);
    }
  }

  void allow(const Expr *E) {
    if (const auto *DRE = dyn_cast<DeclRefExpr>(E->IgnoreParens()))
      Allowed.insert(DRE);
  }

  void allowObject(const Expr *E) { allow(ignoreParenNoOpCasts(E)); }

  llvm::DenseSet<const DeclRefExpr *> Allowed;
};

/// A pointer or smart pointer the analysis tracks: a variable (Root, no
/// Fields), or a chain of fields of the object a variable, or `this`,
/// designates or points to.
struct Place {
  /// The variable, or null for `this`.
  const VarDecl *Root = nullptr;
  /// The fields, the last one first.
  llvm::SmallVector<const FieldDecl *, 2> Fields;
  /// Whether it is a variable the analysis sees every use of
  /// (TrackableVariableFinder), which only its assignments change.
  bool Private = false;
  /// Whether it is a pointer that a reference designates, which may be any
  /// pointer, so that a store to a field or variable may change it.
  bool Anywhere = false;

  std::vector<const void *> key() const {
    std::vector<const void *> Key{Root};
    Key.insert(Key.end(), Fields.begin(), Fields.end());
    return Key;
  }
};

class NonNullAnalysis {
public:
  NonNullAnalysis(const FunctionDecl *FD, const DereferenceSites &Sites,
                  llvm::ArrayRef<const Expr *> Values, ASTContext &Ctx,
                  llvm::function_ref<bool(const Expr *)> IsDeclaredNonNull,
                  bool StrictAliasing)
      : FD(FD), Sites(Sites), Values(Values.begin(), Values.end()), Ctx(Ctx),
        IsDeclaredNonNull(IsDeclaredNonNull), StrictAliasing(StrictAliasing) {}

  NonNullResults run() {
    if (FD && FD->doesThisDeclarationHaveABody()) {
      TrackableVariableFinder Finder;
      Finder.TraverseDecl(FD);
      for (auto [VD, Trackable] : Finder.Variables)
        if (Trackable)
          PrivateVariables.insert(VD);
      FullExpressions = std::move(Finder.FullExpressions);
      for (const VarDecl *VD : PrivateVariables) {
        Place P;
        P.Root = VD;
        P.Private = true;
        addPlace(P);
      }
      findPlacesInMemory();
    }
    analyzeBody();
    // What is not evaluated in the body analyzed (in a block, a default
    // argument, unreachable code) is only known to be non-null if it is
    // whatever the state.
    llvm::BitVector Unknown(Places.size());
    for (const Expr *E : Values)
      if (!Evaluated.contains(E) && isNonNull(E, Unknown))
        Result.Values.insert(E);
    // A site that appears more than once must be non-null at each.
    for (const Expr *E : MaybeNull)
      Result.Dereferences.erase(E);
    for (const Expr *E : MaybeNullValues)
      Result.Values.erase(E);
    return std::move(Result);
  }

private:
  void addPlace(const Place &P) {
    auto [It, Inserted] = Index.try_emplace(P.key(), Places.size());
    if (Inserted)
      Places.push_back(P);
  }

  /// Adds the places in memory the body names more than once: one named
  /// only once (where it is dereferenced) is never known to be non-null.
  /// Adds none if something the CFG does not show may write memory: a
  /// coroutine may be suspended, and the release of an object by automatic
  /// reference counting may run any code.
  void findPlacesInMemory() {
    const Stmt *Body = FD->getBody();
    if (isa_and_nonnull<CoroutineBodyStmt>(Body))
      return;
    std::map<std::vector<const void *>, std::pair<Place, unsigned>> Named;
    llvm::SmallVector<const Stmt *, 32> Worklist{Body};
    while (!Worklist.empty()) {
      const Stmt *S = Worklist.pop_back_val();
      if (!S)
        continue;
      if (const auto *Cleanups = dyn_cast<ExprWithCleanups>(S);
          (Cleanups && Ctx.getLangOpts().ObjCAutoRefCount &&
           Cleanups->cleanupsHaveSideEffects()) ||
          isa<ObjCAutoreleasePoolStmt>(S))
        return;
      if (const auto *DS = dyn_cast<DeclStmt>(S))
        for (const Decl *D : DS->decls())
          if (const auto *VD = dyn_cast<VarDecl>(D))
            if (QualType::DestructionKind Kind =
                    VD->getType().isDestructedType();
                Kind != QualType::DK_none &&
                Kind != QualType::DK_cxx_destructor)
              return;
      if (isa<DeclRefExpr, MemberExpr>(S))
        if (std::optional<Place> P = describe(cast<Expr>(S)); P && !P->Private)
          ++Named.try_emplace(P->key(), *P, 0).first->second.second;
      llvm::append_range(Worklist, S->children());
    }
    for (auto &[Key, Entry] : Named)
      if (Entry.second > 1)
        addPlace(Entry.first);
  }

  void analyzeBody() {
    // Without a place to know about, the state does not matter.
    if (Places.empty() ||
        (llvm::none_of(Values,
                       [this](const Expr *E) { return mentionsPlace(E); }) &&
         llvm::none_of(Sites, [this](const auto &Site) {
           return placeOf(Site.second).has_value();
         })))
      return;

    Memory.resize(Places.size());
    Anywhere.resize(Places.size());
    auto AddTo = [this](llvm::BitVector &Mask, unsigned I) {
      Mask.resize(Places.size());
      Mask.set(I);
    };
    for (auto [I, P] : llvm::enumerate(Places)) {
      if (P.Root)
        AddTo(OfRoot[P.Root], I);
      if (P.Private)
        continue;
      Memory.set(I);
      if (P.Anywhere)
        Anywhere.set(I);
      for (const FieldDecl *F : P.Fields)
        AddTo(OfFieldType[fieldType(F)], I);
    }

    CFG::BuildOptions Options;
    Options.setAllAlwaysAdd();
    // Destructors may write memory.
    if (Memory.any()) {
      Options.AddImplicitDtors = Options.AddTemporaryDtors = true;
      findMovedFromTemporaries();
    }
    std::unique_ptr<CFG> Graph =
        CFG::buildCFG(FD, FD->getBody(), &Ctx, Options);
    if (!Graph)
      return;

    std::vector<std::optional<llvm::BitVector>> In(Graph->getNumBlockIDs());
    In[Graph->getEntry().getBlockID()] = llvm::BitVector(Places.size());
    PostOrderCFGView PostOrder(Graph.get());
    ForwardDataflowWorklist Worklist(*Graph, &PostOrder);
    Worklist.enqueueBlock(&Graph->getEntry());
    // Nothing is known where an exception is caught.
    for (const CFGBlock *Try : Graph->try_blocks()) {
      In[Try->getBlockID()] = llvm::BitVector(Places.size());
      Worklist.enqueueBlock(Try);
    }
    while (const CFGBlock *B = Worklist.dequeue()) {
      llvm::BitVector State = *In[B->getBlockID()];
      for (const CFGElement &Elem : *B)
        transfer(State, Elem, /*Record=*/false);
      for (auto [I, Succ] : llvm::enumerate(B->succs())) {
        if (!Succ)
          continue;
        llvm::BitVector Out = State;
        refine(Out, *B, /*TrueBranch=*/I == 0);
        std::optional<llvm::BitVector> &SuccIn = In[Succ->getBlockID()];
        if (!SuccIn) {
          SuccIn = std::move(Out);
          Worklist.enqueueBlock(Succ);
        } else if (!SuccIn->subsetOf(Out)) {
          *SuccIn &= Out;
          Worklist.enqueueBlock(Succ);
        }
      }
    }

    for (const CFGBlock *B : *Graph) {
      if (!In[B->getBlockID()])
        continue;
      llvm::BitVector State = *In[B->getBlockID()];
      for (const CFGElement &Elem : *B)
        transfer(State, Elem, /*Record=*/true);
    }
  }

  /// Finds the temporary standard smart pointers that a standard smart
  /// pointer is assigned or constructed from by a move (MovedFrom), which
  /// hold null when they are destroyed.
  void findMovedFromTemporaries() {
    auto Note = [this](const FunctionDecl *Callee, unsigned Param,
                       const Expr *Arg) {
      if (Param >= Callee->getNumParams() ||
          !Callee->getParamDecl(Param)->getType()->isRValueReferenceType() ||
          !isSmartPointer(Arg->getType()))
        return;
      while (true) {
        Arg = ignoreParenNoOpCasts(Arg);
        if (const auto *Temporary = dyn_cast<MaterializeTemporaryExpr>(Arg))
          Arg = Temporary->getSubExpr();
        else if (const auto *Cast = dyn_cast<CXXFunctionalCastExpr>(Arg))
          Arg = Cast->getSubExpr();
        else
          break;
      }
      if (const auto *Bind = dyn_cast<CXXBindTemporaryExpr>(Arg))
        MovedFrom.insert(Bind);
    };
    llvm::SmallVector<const Stmt *, 32> Worklist{FD ? FD->getBody() : nullptr};
    while (!Worklist.empty()) {
      const Stmt *S = Worklist.pop_back_val();
      if (!S)
        continue;
      llvm::append_range(Worklist, S->children());
      if (const auto *Op = dyn_cast<CXXOperatorCallExpr>(S)) {
        const auto *MD = dyn_cast_or_null<CXXMethodDecl>(Op->getDirectCallee());
        if (MD && Op->getOperator() == OO_Equal && Op->getNumArgs() == 2 &&
            isSmartPointer(MD->getParent()))
          Note(MD, 0, Op->getArg(1));
      } else if (const auto *Construct = dyn_cast<CXXConstructExpr>(S)) {
        if (Construct->getNumArgs() >= 1 &&
            isSmartPointer(Construct->getConstructor()->getParent()))
          Note(Construct->getConstructor(), 0, Construct->getArg(0));
      }
    }
  }

  /// \returns whether whether \p E is non-null may depend on the state: it
  /// names a tracked place.
  bool mentionsPlace(const Expr *E) const {
    llvm::SmallVector<const Stmt *, 8> Worklist{E};
    while (!Worklist.empty()) {
      const Stmt *S = Worklist.pop_back_val();
      if (const auto *Sub = dyn_cast_or_null<Expr>(S); Sub && placeOf(Sub))
        return true;
      if (S)
        llvm::append_range(Worklist, S->children());
    }
    return false;
  }

  /// \returns the place whose value \p E is, if it can be one: a variable, or
  /// a chain of fields (through `.` and `->`) of a variable or `this`, of
  /// object pointer or standard smart pointer type, none of them volatile;
  /// `p.get()` and `p.operator bool()` are as null as the smart pointer `p`.
  std::optional<Place> describe(const Expr *E) const {
    E = E->IgnoreParenImpCasts();
    if (const auto *Call = dyn_cast<CXXMemberCallExpr>(E);
        Call && isSmartPointerObserver(Call->getMethodDecl()) &&
        (Call->getType()->isPointerType() || Call->getType()->isBooleanType()))
      E = Call->getImplicitObjectArgument()->IgnoreParenImpCasts();
    QualType T = E->getType();
    if (!(T->isObjectPointerType() || isSmartPointer(T)) ||
        T.isVolatileQualified())
      return std::nullopt;
    Place P;
    bool ThroughPointer = false;
    while (const auto *ME = dyn_cast<MemberExpr>(E)) {
      const auto *F = dyn_cast<FieldDecl>(ME->getMemberDecl());
      if (!F || ME->getType().isVolatileQualified() ||
          F->getType()->isReferenceType() || F->getParent()->isUnion())
        return std::nullopt;
      P.Fields.push_back(F);
      E = ME->getBase()->IgnoreParenImpCasts();
      ThroughPointer = ME->isArrow();
      // `(*p).m` is `p->m`.
      if (const auto *UO = dyn_cast<UnaryOperator>(E);
          !ThroughPointer && UO && UO->getOpcode() == UO_Deref) {
        E = UO->getSubExpr()->IgnoreParenImpCasts();
        ThroughPointer = true;
      }
    }
    if (isa<CXXThisExpr>(E)) {
      if (P.Fields.empty())
        return std::nullopt;
      return P;
    }
    const auto *DRE = dyn_cast<DeclRefExpr>(E);
    const auto *VD = DRE ? dyn_cast<VarDecl>(DRE->getDecl()) : nullptr;
    if (!VD || VD->isWeak() || DRE->refersToEnclosingVariableOrCapture() ||
        DRE->getType().isVolatileQualified())
      return std::nullopt;
    P.Root = VD;
    P.Private = P.Fields.empty() && PrivateVariables.contains(VD);
    // A reference may designate any pointer: one in a field or variable a
    // store names otherwise.
    P.Anywhere = VD->getType()->isReferenceType() &&
                 (P.Fields.empty() || ThroughPointer);
    return P;
  }

  std::optional<unsigned> placeOf(const Expr *E) const {
    std::optional<Place> P = describe(E);
    if (!P)
      return std::nullopt;
    auto It = Index.find(P->key());
    if (It == Index.end())
      return std::nullopt;
    return It->second;
  }

  bool isNonNull(const Expr *E, const llvm::BitVector &State) const {
    if (IsDeclaredNonNull(E))
      return true;
    while (true) {
      E = E->IgnoreParens();
      const auto *Cast = dyn_cast<ImplicitCastExpr>(E);
      if (!Cast)
        break;
      switch (Cast->getCastKind()) {
      case CK_ArrayToPointerDecay:
      case CK_FunctionToPointerDecay:
        return !refersToWeak(Cast->getSubExpr());
      case CK_NoOp:
      case CK_LValueToRValue:
      case CK_BitCast:
      case CK_DerivedToBase:
      case CK_UncheckedDerivedToBase:
        E = Cast->getSubExpr();
        continue;
      default:
        return false;
      }
    }
    // Placement new returns its argument, which may be null.
    if (const auto *New = dyn_cast<CXXNewExpr>(E))
      return New->getNumPlacementArgs() == 0 &&
             !New->shouldNullCheckAllocation();
    // `&*p` and `&p[i]` are only as non-null as `p`; in C they are not even
    // dereferences that would have been undefined.
    if (const auto *UO = dyn_cast<UnaryOperator>(E)) {
      const Expr *Operand = UO->getSubExpr()->IgnoreParens();
      return UO->getOpcode() == UO_AddrOf && !refersToWeak(Operand) &&
             !isa<UnaryOperator, ArraySubscriptExpr>(Operand);
    }
    if (const auto *CO = dyn_cast<ConditionalOperator>(E))
      return isNonNull(CO->getTrueExpr(), State) &&
             isNonNull(CO->getFalseExpr(), State);
    if (isa<CXXThisExpr>(E))
      return true;
    std::optional<unsigned> P = placeOf(E);
    return P && State.test(*P);
  }

  void transfer(llvm::BitVector &State, const CFGElement &Elem, bool Record) {
    std::optional<CFGStmt> CS = Elem.getAs<CFGStmt>();
    // The other elements the CFG has (destructors, cleanup functions) run
    // code; but destroying a smart pointer moved from (the temporary of
    // `u = std::make_unique<T>()`) does nothing.
    if (!CS) {
      if (std::optional<CFGTemporaryDtor> Dtor = Elem.getAs<CFGTemporaryDtor>();
          Dtor && MovedFrom.contains(Dtor->getBindTemporaryExpr()))
        return;
      State.reset(Memory);
      return;
    }
    const Stmt *S = CS->getStmt();
    if (const auto *E = dyn_cast<Expr>(S)) {
      if (Record && Values.contains(E)) {
        Evaluated.insert(E);
        (isNonNull(E, State) ? Result.Values : MaybeNullValues).insert(E);
      }
      auto Site = Sites.find(E);
      if (Site != Sites.end())
        if (std::optional<unsigned> P = placeOf(Site->second)) {
          if (Record)
            (State.test(*P) ? Result.Dereferences : MaybeNull).insert(E);
          // Had it been null, the dereference would have been undefined.
          State.set(*P);
        }
    }
    // The places assigned or declared, with whether their value is non-null
    // in the state before. A place in memory assigned by a full expression
    // (where the order of evaluation is what the CFG shows) is non-null
    // until something may write it again, as one in a variable is.
    llvm::SmallVector<std::pair<unsigned, bool>, 1> Assigned;
    bool Full = isa<Expr>(S) && FullExpressions.contains(cast<Expr>(S));
    if (const auto *BO = dyn_cast<BinaryOperator>(S);
        BO && BO->getOpcode() == BO_Assign)
      if (std::optional<unsigned> P = placeOf(BO->getLHS());
          P && (Places[*P].Private || Full))
        Assigned.push_back({*P, isNonNull(BO->getRHS(), State)});
    // Assigning a smart pointer (`u = std::make_unique<T>()`), or resetting
    // it to a pointer (`u.reset(new T)`).
    if (const auto *Op = dyn_cast<CXXOperatorCallExpr>(S);
        Full && Op && Op->getOperator() == OO_Equal && Op->getNumArgs() == 2)
      if (std::optional<unsigned> P = placeOf(Op->getArg(0));
          P && isSmartPointer(Op->getArg(0)->getType()))
        Assigned.push_back({*P, isNonNullSmartPointer(Op->getArg(1), State)});
    if (const auto *Call = dyn_cast<CXXMemberCallExpr>(S); Call && Full) {
      const CXXMethodDecl *MD = Call->getMethodDecl();
      if (MD && isSmartPointer(MD->getParent()) && MD->getIdentifier() &&
          MD->getName() == "reset" && Call->getNumArgs() >= 1 &&
          Call->getArg(0)->getType()->isPointerType())
        if (std::optional<unsigned> P =
                placeOf(Call->getImplicitObjectArgument()))
          Assigned.push_back({*P, isNonNull(Call->getArg(0), State)});
    }
    if (const auto *DS = dyn_cast<DeclStmt>(S))
      for (const Decl *D : DS->decls())
        if (const auto *VD = dyn_cast<VarDecl>(D)) {
          auto It = Index.find({VD});
          if (It != Index.end() && Places[It->second].Private)
            Assigned.push_back(
                {It->second,
                 VD->getInit() &&
                     (VD->getType()->isObjectPointerType()
                          ? isNonNull(VD->getInit(), State)
                          : isNonNullSmartPointer(VD->getInit(), State))});
        }
    forgetWritten(State, S);
    for (auto [P, NonNull] : Assigned)
      State[P] = NonNull;
  }

  /// \returns whether the standard smart pointer \p E, initializing or
  /// assigned to another, is non-null in \p State: what `std::make_unique`
  /// and the like return (they throw rather than return null), one
  /// constructed from a non-null pointer or from a non-null smart pointer,
  /// or a place known to be non-null.
  bool isNonNullSmartPointer(const Expr *E,
                             const llvm::BitVector &State) const {
    E = E->IgnoreImplicit();
    if (const auto *Cast = dyn_cast<CXXFunctionalCastExpr>(E))
      return isNonNullSmartPointer(Cast->getSubExpr(), State);
    if (const auto *Construct = dyn_cast<CXXConstructExpr>(E)) {
      if (!isSmartPointer(Construct->getType()) || Construct->getNumArgs() == 0)
        return false;
      const Expr *Arg = Construct->getArg(0);
      // `std::shared_ptr<T>(p, deleter)` holds `p`; the aliasing
      // constructor (`std::shared_ptr<T>(r, p)`) is not followed.
      if (Arg->getType()->isPointerType())
        return isNonNull(Arg, State);
      return Construct->getNumArgs() == 1 && isNonNullSmartPointer(Arg, State);
    }
    if (const auto *Call = dyn_cast<CallExpr>(E)) {
      const FunctionDecl *Callee = Call->getDirectCallee();
      if (!Callee || !Callee->isInStdNamespace() || !Callee->getIdentifier())
        return false;
      StringRef Name = Callee->getName();
      if (Name == "move" && Call->getNumArgs() == 1)
        return isNonNullSmartPointer(Call->getArg(0), State);
      return isSmartPointer(Call->getType()) &&
             llvm::is_contained({"make_unique", "make_shared",
                                 "allocate_shared", "make_unique_for_overwrite",
                                 "make_shared_for_overwrite"},
                                Name);
    }
    std::optional<unsigned> P = placeOf(E);
    return P && State.test(*P);
  }

  /// Forgets what \p S may change: what a call, or a store, may write, or the
  /// variable it assigns or declares.
  void forgetWritten(llvm::BitVector &State, const Stmt *S) const {
    // An atomic access may synchronize with another thread, which may have
    // changed anything (the analysis is sound for programs without data
    // races); a volatile access may be a signal to some device or handler.
    if (const auto *Cast = dyn_cast<ImplicitCastExpr>(S);
        Cast && Cast->getCastKind() == CK_LValueToRValue &&
        isAtomicOrVolatile(Cast->getSubExpr()->getType())) {
      State.reset(Memory);
      return;
    }
    if (const auto *Call = dyn_cast<CallExpr>(S)) {
      if (!writesNoMemory(Call))
        State.reset(Memory);
      // Assigning a smart pointer.
      if (const auto *Op = dyn_cast<CXXOperatorCallExpr>(Call);
          Op && Op->getOperator() == OO_Equal && Op->getNumArgs() == 2)
        if (std::optional<unsigned> P = placeOf(Op->getArg(0)))
          State.reset(*P);
      return;
    }
    if (const auto *Construct = dyn_cast<CXXConstructExpr>(S)) {
      if (!Construct->getConstructor()->isTrivial())
        State.reset(Memory);
      return;
    }
    // A default argument or member initializer is not in the CFG; nor is
    // what copying the variables a block captures calls.
    if (isa<CXXNewExpr, CXXDeleteExpr, CXXInheritedCtorInitExpr,
            CXXDefaultArgExpr, CXXDefaultInitExpr, CoroutineSuspendExpr,
            ObjCMessageExpr, PseudoObjectExpr, BlockExpr, AtomicExpr, AsmStmt>(
            S)) {
      State.reset(Memory);
      return;
    }
    const Expr *Target = nullptr;
    if (const auto *BO = dyn_cast<BinaryOperator>(S);
        BO && BO->isAssignmentOp())
      Target = BO->getLHS();
    else if (const auto *UO = dyn_cast<UnaryOperator>(S);
             UO && UO->isIncrementDecrementOp())
      Target = UO->getSubExpr();
    if (Target) {
      if (isAtomicOrVolatile(Target->getType()))
        State.reset(Memory);
      else
        forgetStored(State, Target);
      return;
    }
    if (const auto *DS = dyn_cast<DeclStmt>(S))
      for (const Decl *D : DS->decls())
        if (const auto *VD = dyn_cast<VarDecl>(D))
          forgetRootedAt(State, VD);
  }

  /// Forgets what a store to \p Target may change.
  void forgetStored(llvm::BitVector &State, const Expr *Target) const {
    Target = ignoreParenNoOpCasts(Target);
    QualType T = Target->getType();
    bool MayHoldFields = T->isRecordType() || T->isArrayType();
    if (const auto *DRE = dyn_cast<DeclRefExpr>(Target))
      if (const auto *VD = dyn_cast<VarDecl>(DRE->getDecl())) {
        forgetRootedAt(State, VD);
        if (PrivateVariables.contains(VD))
          return;
        if (!VD->getType()->isReferenceType() && !MayHoldFields &&
            StrictAliasing) {
          if (mayStorePointer(T))
            State.reset(Anywhere);
          return;
        }
      }
    // A field of a type may be accessed as a field of another class, as in
    // the common initial sequence of the members of a union.
    if (const auto *ME = dyn_cast<MemberExpr>(Target))
      if (const auto *F = dyn_cast<FieldDecl>(ME->getMemberDecl())) {
        // A reference may designate any object; another member of a union
        // may be any type.
        if (F->getType()->isReferenceType() || F->getParent()->isUnion() ||
            !StrictAliasing) {
          if (mayStore(T) || F->getParent()->isUnion())
            State.reset(Memory);
          return;
        }
        if (!MayHoldFields) {
          if (auto It = OfFieldType.find(fieldType(F)); It != OfFieldType.end())
            State.reset(It->second);
          if (mayStorePointer(T))
            State.reset(Anywhere);
          return;
        }
      }
    if (mayStore(T))
      State.reset(Memory);
  }

  /// \returns whether a store of type \p T may change a pointer; any may
  /// without the strict aliasing rules (-fno-strict-aliasing).
  bool mayStore(QualType T) const {
    return !StrictAliasing || mayStorePointer(T);
  }

  static bool isAtomicOrVolatile(QualType T) {
    return T->isAtomicType() || T.isVolatileQualified();
  }

  void forgetRootedAt(llvm::BitVector &State, const VarDecl *VD) const {
    if (auto It = OfRoot.find(VD); It != OfRoot.end())
      State.reset(It->second);
  }

  static const Type *fieldType(const FieldDecl *F) {
    return F->getType().getCanonicalType().getUnqualifiedType().getTypePtr();
  }

  /// \returns whether \p Call is known not to write memory: a builtin that
  /// does not (`__builtin_expect`, `std::move`), a function declared `const`
  /// or `pure` (whose calls the compiler assumes do not either), or an
  /// observer of a standard smart pointer.
  bool writesNoMemory(const CallExpr *Call) const {
    if (llvm::any_of(Call->arguments(), [](const Expr *Arg) {
          return isa<CXXDefaultArgExpr>(Arg->IgnoreImplicit());
        }))
      return false;
    // A builtin returning nothing only matters for an effect (a memory
    // barrier, say), as may those of a target.
    if (unsigned ID = Call->getBuiltinCallee())
      return !Ctx.BuiltinInfo.isTSBuiltin(ID) &&
             !Call->getType()->isVoidType() &&
             (Ctx.BuiltinInfo.isConst(ID) || Ctx.BuiltinInfo.isPure(ID));
    const FunctionDecl *Callee = Call->getDirectCallee();
    if (!Callee)
      return false;
    const auto *MD = dyn_cast<CXXMethodDecl>(Callee);
    if ((Callee->hasAttr<ConstAttr>() || Callee->hasAttr<PureAttr>()) &&
        !(MD && MD->isVirtual()))
      return true;
    if (isSmartPointerObserver(MD))
      return true;
    const auto *Op = dyn_cast<CXXOperatorCallExpr>(Call);
    return Op && isSmartPointerComparison(Op);
  }

  /// Applies what taking the true or false branch of \p B tells about the
  /// pointer tested by its condition.
  void refine(llvm::BitVector &State, const CFGBlock &B, bool TrueBranch) {
    // Only these terminators branch on the truth of their condition; a
    // switch, for one, does not.
    if (!isa_and_nonnull<IfStmt, WhileStmt, DoStmt, ForStmt,
                         AbstractConditionalOperator, BinaryOperator>(
            B.getTerminatorStmt()))
      return;
    const Expr *Cond = B.getLastCondition();
    if (!Cond)
      return;
    // The branch on which the tested pointer is non-null.
    bool NonNullBranch = true;
    while (true) {
      Cond = Cond->IgnoreParenImpCasts();
      if (const auto *UO = dyn_cast<UnaryOperator>(Cond);
          UO && UO->getOpcode() == UO_LNot) {
        NonNullBranch = !NonNullBranch;
        Cond = UO->getSubExpr();
        continue;
      }
      if (const auto *Call = dyn_cast<CallExpr>(Cond);
          Call && Call->getBuiltinCallee() == Builtin::BI__builtin_expect) {
        Cond = Call->getArg(0);
        continue;
      }
      break;
    }
    // A comparison, built-in or of smart pointers, with null.
    std::optional<BinaryOperatorKind> Opcode;
    const Expr *LHS = nullptr, *RHS = nullptr;
    if (const auto *BO = dyn_cast<BinaryOperator>(Cond)) {
      Opcode = BO->getOpcode();
      LHS = BO->getLHS();
      RHS = BO->getRHS();
    } else if (const auto *Op = dyn_cast<CXXOperatorCallExpr>(Cond);
               Op && Op->getNumArgs() == 2 && isSmartPointerComparison(Op)) {
      Opcode = Op->getOperator() == OO_EqualEqual ? BO_EQ : BO_NE;
      LHS = Op->getArg(0);
      RHS = Op->getArg(1);
    } else if (const auto *Rewritten =
                   dyn_cast<CXXRewrittenBinaryOperator>(Cond);
               Rewritten && isSmartPointerComparison(Rewritten)) {
      CXXRewrittenBinaryOperator::DecomposedForm Form =
          Rewritten->getDecomposedForm();
      Opcode = Form.Opcode;
      LHS = Form.LHS;
      RHS = Form.RHS;
    }
    std::optional<unsigned> P;
    if (Opcode && BinaryOperator::isEqualityOp(*Opcode)) {
      auto IsNull = [this](const Expr *E) {
        return E->isNullPointerConstant(Ctx, Expr::NPC_ValueDependentIsNotNull);
      };
      if (IsNull(RHS))
        P = placeOf(LHS);
      else if (IsNull(LHS))
        P = placeOf(RHS);
      if (*Opcode == BO_EQ)
        NonNullBranch = !NonNullBranch;
    } else if (!Opcode) {
      P = placeOf(Cond);
    }
    if (P && TrueBranch == NonNullBranch)
      State.set(*P);
  }

  const FunctionDecl *FD;
  const DereferenceSites &Sites;
  llvm::SmallSetVector<const Expr *, 8> Values;
  ASTContext &Ctx;
  llvm::function_ref<bool(const Expr *)> IsDeclaredNonNull;
  bool StrictAliasing;
  llvm::DenseSet<const VarDecl *> PrivateVariables;
  /// See TrackableVariableFinder::FullExpressions.
  llvm::DenseSet<const Expr *> FullExpressions;
  std::vector<Place> Places;
  std::map<std::vector<const void *>, unsigned> Index;
  /// The places in memory; those a reference designates; those with a
  /// field of a type; those rooted at a variable.
  llvm::BitVector Memory, Anywhere;
  llvm::DenseMap<const Type *, llvm::BitVector> OfFieldType;
  llvm::DenseMap<const VarDecl *, llvm::BitVector> OfRoot;
  NonNullResults Result;
  llvm::DenseSet<const Expr *> MaybeNull;
  llvm::DenseSet<const Expr *> MaybeNullValues;
  /// The values evaluated in the body analyzed.
  llvm::DenseSet<const Expr *> Evaluated;
  /// See findMovedFromTemporaries.
  llvm::DenseSet<const CXXBindTemporaryExpr *> MovedFrom;
};

} // namespace

bool ssaf::isTrackedSmartPointer(QualType T) { return isSmartPointer(T); }

bool ssaf::refersToWeak(const Expr *E) {
  while (true) {
    E = E->IgnoreParenImpCasts();
    if (const auto *ME = dyn_cast<MemberExpr>(E); ME && !ME->isArrow()) {
      E = ME->getBase();
      continue;
    }
    if (const auto *ASE = dyn_cast<ArraySubscriptExpr>(E);
        ASE &&
        ASE->getBase()->IgnoreParenImpCasts()->getType()->isArrayType()) {
      E = ASE->getBase();
      continue;
    }
    const auto *DRE = dyn_cast<DeclRefExpr>(E);
    return DRE && DRE->getDecl()->isWeak();
  }
}

NonNullResults
ssaf::analyzeNonNull(const FunctionDecl *FD, const DereferenceSites &Sites,
                     llvm::ArrayRef<const Expr *> Values, ASTContext &Ctx,
                     llvm::function_ref<bool(const Expr *)> IsDeclaredNonNull,
                     bool StrictAliasing) {
  return NonNullAnalysis(FD, Sites, Values, Ctx, IsDeclaredNonNull,
                         StrictAliasing)
      .run();
}
