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
//  - Automatic variables that are only read or assigned (smart pointers:
//    only observed or assigned), and only read in lambdas and blocks, so
//    aliasing does not have to be considered. Only assignments change them.
//
//  - Values in memory: a variable whose address may be known elsewhere (a
//    global, a static, an aliased local, what a reference designates), or a
//    field of a variable or of `this` (`v.a`, `p->a`, `this->a`). They are all
//    forgotten at any call (but builtins that write nothing, and the
//    observers of standard smart pointers), destructor, inline assembly
//    statement, and any store but one to a local variable (which forgets
//    the places rooted at it): a store to a field, a global, or through a
//    pointer or a reference. That is simple and close enough: an estimate
//    that rewards checking a pointer right before using it. Assigning one a
//    non-null value (a store, assigning or resetting a smart pointer) makes
//    it known to be non-null. They are not tracked where automatic reference
//    counting releases objects where the CFG does not show it.
//
// The CFG has the member initializers of a constructor, and no exception
// edges: catch handlers are not reachable from the
// entry, so they are analyzed as if reached in any state, and what follows a
// try block is joined with them.
//
//===----------------------------------------------------------------------===//

#include "UnsafetyScoreNonNull.h"
#include "UnsafetyScoreExtractionConfig.h"
#include "UnsafetyScoreLibrary.h"
#include "UnsafetyScoreUtils.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/CXXInheritance.h"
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
#include "llvm/ADT/SmallPtrSet.h"
#include <map>
#include <optional>
#include <vector>

using namespace clang;
using namespace ssaf;

namespace {

/// \returns whether \p MD, a member function of a standard smart pointer,
/// tells whether it is null or dereferences it, without changing anything:
/// `get`, `operator bool`, `operator*`, `operator->`, `operator[]`; or is
/// one of a smart pointer of the extraction configuration \p K.
bool isSmartPointerObserver(const CXXMethodDecl *MD,
                            const SmartPointerKnowledge *K) {
  if (K && K->isObserver(MD))
    return true;
  if (!MD || !isTrackedSmartPointer(MD->getParent()))
    return false;
  if (const auto *Conversion = dyn_cast<CXXConversionDecl>(MD))
    return Conversion->getConversionType()->isBooleanType();
  if (MD->getIdentifier())
    return MD->getName() == "get";
  return llvm::is_contained({OO_Star, OO_Arrow, OO_Subscript},
                            MD->getOverloadedOperator());
}

/// \returns whether \p Call is a comparison of standard smart pointers (or of
/// one with `nullptr`) by the library, or of smart pointers the extraction
/// configuration \p K says are nullable.
bool isSmartPointerComparison(const CXXOperatorCallExpr *Call,
                              const SmartPointerKnowledge *K) {
  const FunctionDecl *FD = Call->getDirectCallee();
  if (!FD || !llvm::is_contained({OO_EqualEqual, OO_ExclaimEqual},
                                 Call->getOperator()))
    return false;
  return llvm::any_of(Call->arguments(), [&](const Expr *Arg) {
    return (FD->isInStdNamespace() && isTrackedSmartPointer(Arg->getType())) ||
           (K && K->isFollowed(Arg->getType()));
  });
}

/// \returns whether \p T is a smart pointer whose null checks are followed:
/// a standard one, or one \p K says is nullable.
bool isFollowedSmartPointer(QualType T, const SmartPointerKnowledge *K) {
  return isTrackedSmartPointer(T) || (K && K->isFollowed(T));
}

/// Finds the automatic variables of the types \p IsCandidate accepts (object
/// pointers and standard smart pointers, or integers) whose every reference
/// reads them or is the left-hand side of an assignment whose result is only
/// read, if used; for a standard smart pointer, observes or assigns it. Any
/// other reference (taking the address, binding a reference, incrementing,
/// calling `reset`), or assigning it in a lambda or block, disqualifies the
/// variable.
class TrackableVariableFinder : public ConstDynamicRecursiveASTVisitor {
public:
  TrackableVariableFinder(llvm::function_ref<bool(QualType)> IsCandidate,
                          const SmartPointerKnowledge *K)
      : IsCandidate(IsCandidate), K(K) {}

  /// The candidate variables, mapped to whether they can be tracked.
  llvm::MapVector<const VarDecl *, bool> Variables;

  bool VisitDeclRefExpr(const DeclRefExpr *DRE) override {
    const auto *VD = dyn_cast<VarDecl>(DRE->getDecl());
    if (!VD || !VD->hasLocalStorage() || !IsCandidate(VD->getType()) ||
        VD->getType().isVolatileQualified())
      return true;
    bool &Trackable = Variables.try_emplace(VD, true).first->second;
    // A lambda or block body may run whenever it is called: one that only
    // reads the variable (it captured by reference) does not change it, any
    // other use may, behind our back.
    if (!Allowed.contains(DRE) ||
        (DRE->refersToEnclosingVariableOrCapture() && Assigned.contains(DRE)))
      Trackable = false;
    return true;
  }

  // Visited before the operands: an assignment whose result (the variable)
  // an expression uses other than by reading it (`int *&r = (p = q)`,
  // `(u = f()).reset()`) does not assign it only.
  bool VisitStmt(const Stmt *S) override {
    const auto *E = dyn_cast<Expr>(S);
    if (!E)
      return true;
    // What gives the result of an operand uses it if it is used.
    const Expr *Passed = nullptr;
    if (const auto *Paren = dyn_cast<ParenExpr>(E))
      Passed = Paren->getSubExpr();
    else if (const auto *Full = dyn_cast<FullExpr>(E))
      Passed = Full->getSubExpr();
    else if (const auto *BO = dyn_cast<BinaryOperator>(E);
             BO && BO->getOpcode() == BO_Comma)
      Passed = BO->getRHS();
    if (Passed) {
      if (ResultUsed.contains(E))
        useResult(Passed);
      return true;
    }
    if (const auto *Cast = dyn_cast<CastExpr>(E);
        Cast &&
        llvm::is_contained({CK_LValueToRValue, CK_ToVoid}, Cast->getCastKind()))
      return true;
    for (const Stmt *Child : E->children())
      if (const auto *Operand = dyn_cast_or_null<Expr>(Child))
        useResult(Operand);
    return true;
  }

  bool VisitVarDecl(const VarDecl *VD) override {
    if (VD->getType()->isReferenceType() && VD->getInit())
      useResult(VD->getInit());
    return true;
  }

  bool VisitImplicitCastExpr(const ImplicitCastExpr *ICE) override {
    if (ICE->getCastKind() == CK_LValueToRValue)
      allow(ICE->getSubExpr());
    return true;
  }

  bool VisitBinaryOperator(const BinaryOperator *BO) override {
    if (BO->getOpcode() == BO_Assign && !ResultUsed.contains(BO))
      allow(BO->getLHS(), /*Assigns=*/true);
    return true;
  }

  bool VisitCXXMemberCallExpr(const CXXMemberCallExpr *Call) override {
    if (isSmartPointerObserver(Call->getMethodDecl(), K))
      allowObject(Call->getImplicitObjectArgument());
    return true;
  }

  bool VisitCXXOperatorCallExpr(const CXXOperatorCallExpr *Call) override {
    const auto *MD = dyn_cast_or_null<CXXMethodDecl>(Call->getDirectCallee());
    if (Call->getNumArgs() == 0)
      return true;
    if (isSmartPointerObserver(MD, K))
      allowObject(Call->getArg(0));
    else if (Call->getOperator() == OO_Equal && MD &&
             !ResultUsed.contains(Call) &&
             (isTrackedSmartPointer(MD->getParent()) ||
              (K && K->isFollowed(MD->getParent()))))
      allowObject(Call->getArg(0), /*Assigns=*/true);
    else if (isSmartPointerComparison(Call, K))
      llvm::for_each(Call->arguments(),
                     [this](const Expr *Arg) { allowObject(Arg); });
    return true;
  }

  // Without visiting implicit code, only the operands of a rewritten
  // comparison are visited, not the call of the operator it uses (visited
  // first here, so its operands are allowed).
  bool VisitCXXRewrittenBinaryOperator(
      const CXXRewrittenBinaryOperator *Op) override {
    return TraverseStmt(Op->getSemanticForm());
  }

private:
  void allow(const Expr *E, bool Assigns = false) {
    if (const auto *DRE = dyn_cast<DeclRefExpr>(E->IgnoreParens())) {
      Allowed.insert(DRE);
      if (Assigns)
        Assigned.insert(DRE);
    }
  }

  void allowObject(const Expr *E, bool Assigns = false) {
    allow(ignoreParenNoOpCasts(E), Assigns);
  }

  /// Records that the result of \p E is used, if it may be an assignment's.
  void useResult(const Expr *E) {
    const auto *BO = dyn_cast<BinaryOperator>(E);
    const auto *Op = dyn_cast<CXXOperatorCallExpr>(E);
    if (isa<ParenExpr, FullExpr>(E) ||
        (BO && llvm::is_contained({BO_Assign, BO_Comma}, BO->getOpcode())) ||
        (Op && Op->getOperator() == OO_Equal))
      ResultUsed.insert(E);
  }

  llvm::function_ref<bool(QualType)> IsCandidate;
  const SmartPointerKnowledge *K;
  llvm::DenseSet<const DeclRefExpr *> Allowed;
  /// Those of Allowed that assign the variable.
  llvm::DenseSet<const DeclRefExpr *> Assigned;
  /// The expressions whose result is used other than by reading it.
  llvm::DenseSet<const Expr *> ResultUsed;
};

bool isIntegerCandidate(QualType T) {
  return T->isIntegerType() && !T->isBooleanType();
}

/// \returns the condition \p Cond branches on once what does not change
/// which branch is taken on what it tests is stripped (parentheses, implicit
/// casts, `__builtin_expect`, the rewriting of `a != b` in C++20); \p Negated
/// is flipped for each `!` stripped.
const Expr *peelCondition(const Expr *Cond, bool &Negated,
                          const SmartPointerKnowledge *K = nullptr) {
  while (true) {
    Cond = Cond->IgnoreParenImpCasts();
    if (const auto *UO = dyn_cast<UnaryOperator>(Cond);
        UO && UO->getOpcode() == UO_LNot) {
      Negated = !Negated;
      Cond = UO->getSubExpr();
      continue;
    }
    // `!p` of a smart pointer with an `operator!`.
    if (const auto *Op = dyn_cast<CXXOperatorCallExpr>(Cond);
        Op && Op->getOperator() == OO_Exclaim && Op->getNumArgs() == 1 &&
        isSmartPointerObserver(
            dyn_cast_or_null<CXXMethodDecl>(Op->getDirectCallee()), K)) {
      Negated = !Negated;
      Cond = Op->getArg(0);
      continue;
    }
    if (const auto *Call = dyn_cast<CallExpr>(Cond);
        Call && Call->getBuiltinCallee() == Builtin::BI__builtin_expect) {
      Cond = Call->getArg(0);
      continue;
    }
    // `p != nullptr` in C++20, rewritten to `!(p == nullptr)`.
    if (const auto *Rewritten = dyn_cast<CXXRewrittenBinaryOperator>(Cond)) {
      Cond = Rewritten->getSemanticForm();
      continue;
    }
    return Cond;
  }
}

/// \returns the condition of the block \p B if it branches on its truth.
const Expr *getBranchCondition(const CFGBlock &B) {
  // Only these terminators branch on the truth of their condition; a
  // switch, for one, does not.
  if (!isa_and_nonnull<IfStmt, WhileStmt, DoStmt, ForStmt,
                       AbstractConditionalOperator, BinaryOperator>(
          B.getTerminatorStmt()))
    return nullptr;
  return B.getLastCondition();
}

/// Solves a forward must-analysis of \p NumBits facts over \p Graph, from
/// nothing known at the entry and where an exception is caught: \p Transfer
/// applies an element to the state, \p Refine what taking the true (first)
/// or false successor of a block tells. Then applies each reachable block
/// to its fixed-point state, with Record set.
void solveMustDataflow(
    const CFG &Graph, unsigned NumBits,
    llvm::function_ref<void(llvm::BitVector &, const CFGElement &, bool)>
        Transfer,
    llvm::function_ref<void(llvm::BitVector &, const CFGBlock &, bool)>
        Refine) {
  std::vector<std::optional<llvm::BitVector>> In(Graph.getNumBlockIDs());
  In[Graph.getEntry().getBlockID()] = llvm::BitVector(NumBits);
  PostOrderCFGView PostOrder(&Graph);
  ForwardDataflowWorklist Worklist(Graph, &PostOrder);
  Worklist.enqueueBlock(&Graph.getEntry());
  // Nothing is known where an exception is caught.
  for (const CFGBlock *Try : Graph.try_blocks()) {
    In[Try->getBlockID()] = llvm::BitVector(NumBits);
    Worklist.enqueueBlock(Try);
  }
  while (const CFGBlock *B = Worklist.dequeue()) {
    llvm::BitVector State = *In[B->getBlockID()];
    for (const CFGElement &Elem : *B)
      Transfer(State, Elem, /*Record=*/false);
    for (auto [I, Succ] : llvm::enumerate(B->succs())) {
      if (!Succ)
        continue;
      llvm::BitVector Out = State;
      Refine(Out, *B, /*TrueBranch=*/I == 0);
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
  for (const CFGBlock *B : Graph) {
    if (!In[B->getBlockID()])
      continue;
    llvm::BitVector State = *In[B->getBlockID()];
    for (const CFGElement &Elem : *B)
      Transfer(State, Elem, /*Record=*/true);
  }
}

/// A pointer or smart pointer the analysis tracks: a variable (Root, no
/// Field), or a field of the object a variable, or `this`, designates or
/// points to.
struct Place {
  /// The variable, or null for `this`.
  const VarDecl *Root = nullptr;
  const FieldDecl *Field = nullptr;
  /// Whether it is a variable the analysis sees every use of
  /// (TrackableVariableFinder), which only its assignments change.
  bool Private = false;

  std::pair<const void *, const void *> key() const { return {Root, Field}; }
};

class NonNullAnalysis {
public:
  NonNullAnalysis(const FunctionDecl *FD, const DereferenceSites &Sites,
                  llvm::ArrayRef<const Expr *> Values, ASTContext &Ctx,
                  llvm::function_ref<bool(const Expr *)> IsDeclaredNonNull,
                  const SmartPointerKnowledge &K)
      : FD(FD), Sites(Sites), Values(Values.begin(), Values.end()), Ctx(Ctx),
        IsDeclaredNonNull(IsDeclaredNonNull), K(K) {}

  NonNullResults run() {
    if (FD && FD->doesThisDeclarationHaveABody()) {
      auto IsCandidate = [this](QualType T) {
        return T->isObjectPointerType() || isFollowedSmartPointer(T, &K);
      };
      TrackableVariableFinder Finder(IsCandidate, &K);
      Finder.TraverseDecl(FD);
      for (auto [VD, Trackable] : Finder.Variables)
        if (Trackable)
          PrivateVariables.insert(VD);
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
  /// Adds none if something the CFG does not show may write memory: the
  /// release of an object by automatic reference counting may run any code.
  void findPlacesInMemory() {
    const Stmt *Body = FD->getBody();
    std::map<std::pair<const void *, const void *>, std::pair<Place, unsigned>>
        Named;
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
      if (const auto *Cleanups = dyn_cast<ExprWithCleanups>(S);
          Cleanups && destroysTemporaries(Cleanups))
        DestroysTemporaries.insert(Cleanups->getSubExpr()->IgnoreParens());
      llvm::append_range(Worklist, S->children());
    }
    for (auto &[Key, Entry] : Named)
      if (Entry.second > 1)
        addPlace(Entry.first);
  }

  /// \returns whether destructors that may write memory run at the end of
  /// the full expression \p E: those of its temporaries, but those of the
  /// standard smart pointers moved into another (`u = std::make_unique<T>()`),
  /// which then do nothing.
  /// \returns the temporary \p E is, if any: `std::unique_ptr<T>(new T)`
  /// too.
  static const Expr *temporaryOf(const Expr *E) {
    while (true) {
      E = E->IgnoreParens();
      if (const auto *MTE = dyn_cast<MaterializeTemporaryExpr>(E))
        E = MTE->getSubExpr();
      else if (const auto *Cast = dyn_cast<CastExpr>(E);
               Cast && llvm::is_contained({CK_NoOp, CK_ConstructorConversion},
                                          Cast->getCastKind()))
        E = Cast->getSubExpr();
      else
        return E;
    }
  }

  static bool destroysTemporaries(const ExprWithCleanups *E) {
    llvm::SmallPtrSet<const Expr *, 4> Moved;
    llvm::SmallVector<const Stmt *, 8> Worklist{E->getSubExpr()};
    while (!Worklist.empty()) {
      const Stmt *S = Worklist.pop_back_val();
      if (!S || isa<LambdaExpr, BlockExpr>(S))
        continue;
      // Visited before their arguments.
      if (const auto *Op = dyn_cast<CXXOperatorCallExpr>(S);
          Op && Op->getOperator() == OO_Equal && Op->getNumArgs() == 2 &&
          isTrackedSmartPointer(Op->getArg(0)->getType()))
        Moved.insert(temporaryOf(Op->getArg(1)));
      if (const auto *Construct = dyn_cast<CXXConstructExpr>(S);
          Construct && isTrackedSmartPointer(Construct->getType()))
        for (const Expr *Arg : Construct->arguments())
          Moved.insert(temporaryOf(Arg));
      if (const auto *Bind = dyn_cast<CXXBindTemporaryExpr>(S);
          Bind &&
          !(isTrackedSmartPointer(Bind->getType()) && Moved.contains(Bind)))
        return true;
      llvm::append_range(Worklist, S->children());
    }
    return false;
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
    for (auto [I, P] : llvm::enumerate(Places)) {
      if (P.Root) {
        llvm::BitVector &Rooted = OfRoot[P.Root];
        Rooted.resize(Places.size());
        Rooted.set(I);
      }
      if (!P.Private)
        Memory.set(I);
    }

    CFG::BuildOptions Options;
    Options.setAllAlwaysAdd();
    // The member initializers of a constructor run before its body.
    Options.AddInitializers = true;
    // Destructors may write memory. Those of temporaries are not added: the
    // branches on whether a temporary of a short-circuit condition was
    // constructed would join what each operand showed before the branch on
    // the condition, losing what `p && p->f()` shows; what is in memory is
    // forgotten at the end of the full expression instead (transfer, and
    // refine for a condition).
    if (Memory.any())
      Options.AddImplicitDtors = true;
    std::unique_ptr<CFG> Graph =
        CFG::buildCFG(FD, FD->getBody(), &Ctx, Options);
    if (!Graph)
      return;

    solveMustDataflow(
        *Graph, Places.size(),
        [this](llvm::BitVector &State, const CFGElement &Elem, bool Record) {
          transfer(State, Elem, Record);
        },
        [this](llvm::BitVector &State, const CFGBlock &B, bool TrueBranch) {
          refine(State, B, TrueBranch);
        });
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
  /// a field (through `.` or `->`) of a variable or `this`, of object
  /// pointer or standard smart pointer type, none of them volatile;
  /// `p.get()` and `p.operator bool()` are as null as the smart pointer `p`
  /// (not `*p` nor `p[i]`, which give what it points to).
  std::optional<Place> describe(const Expr *E) const {
    E = E->IgnoreParenImpCasts();
    if (const auto *Call = dyn_cast<CXXMemberCallExpr>(E);
        Call && isSmartPointerObserver(Call->getMethodDecl(), &K) &&
        !llvm::is_contained({OO_Star, OO_Subscript},
                            Call->getMethodDecl()->getOverloadedOperator()) &&
        (Call->getType()->isPointerType() || Call->getType()->isBooleanType()))
      E = Call->getImplicitObjectArgument()->IgnoreParenImpCasts();
    // `p->m` of a smart pointer of the configuration: the builtin `->` of
    // what its `operator->` returns.
    else if (const auto *Op = dyn_cast<CXXOperatorCallExpr>(E);
             Op && Op->getOperator() == OO_Arrow &&
             Op->getType()->isPointerType() &&
             K.isObserver(
                 dyn_cast_or_null<CXXMethodDecl>(Op->getDirectCallee())))
      E = Op->getArg(0)->IgnoreParenImpCasts();
    // A guardian of a pointer (`protect(p)`) is as null as it.
    if (const Expr *Guarded = K.getGuarded(E))
      E = Guarded->IgnoreParenImpCasts();
    QualType T = E->getType();
    if (!(T->isObjectPointerType() || isFollowedSmartPointer(T, &K)) ||
        T.isVolatileQualified())
      return std::nullopt;
    Place P;
    if (const auto *ME = dyn_cast<MemberExpr>(E)) {
      const auto *F = dyn_cast<FieldDecl>(ME->getMemberDecl());
      if (!F || ME->getType().isVolatileQualified() ||
          F->getType()->isReferenceType() || F->getParent()->isUnion())
        return std::nullopt;
      P.Field = F;
      E = ME->getBase()->IgnoreParenImpCasts();
      // `(*p).m` is `p->m`.
      if (const auto *UO = dyn_cast<UnaryOperator>(E);
          !ME->isArrow() && UO && UO->getOpcode() == UO_Deref)
        E = UO->getSubExpr()->IgnoreParenImpCasts();
      // A field of a base the object has twice (not virtually) is two.
      QualType Object = E->getType();
      if (Object->isPointerType())
        Object = Object->getPointeeType();
      if (isAmbiguousBase(Object->getAsCXXRecordDecl(), F->getParent()))
        return std::nullopt;
    }
    if (isa<CXXThisExpr>(E)) {
      if (!P.Field)
        return std::nullopt;
      return P;
    }
    const auto *DRE = dyn_cast<DeclRefExpr>(E);
    const auto *VD = DRE ? dyn_cast<VarDecl>(DRE->getDecl()) : nullptr;
    if (!VD || VD->isWeak() || DRE->refersToEnclosingVariableOrCapture() ||
        DRE->getType().isVolatileQualified())
      return std::nullopt;
    P.Root = VD;
    P.Private = !P.Field && PrivateVariables.contains(VD);
    return P;
  }

  /// \returns whether \p Base is a base class of \p Derived it has more
  /// than one of.
  bool isAmbiguousBase(const CXXRecordDecl *Derived,
                       const RecordDecl *Base) const {
    const auto *BaseClass = dyn_cast<CXXRecordDecl>(Base);
    if (!Derived || !BaseClass || !Derived->hasDefinition() ||
        Derived->getCanonicalDecl() == BaseClass->getCanonicalDecl())
      return false;
    auto [It, Inserted] = AmbiguousBases.try_emplace({Derived, BaseClass});
    if (Inserted) {
      CXXBasePaths Paths(/*FindAmbiguities=*/true, /*RecordPaths=*/false,
                         /*DetectVirtual=*/false);
      It->second = Derived->isDerivedFrom(BaseClass, Paths) &&
                   Paths.isAmbiguous(Ctx.getCanonicalTagType(BaseClass));
    }
    return It->second;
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
    if (const auto *UO = dyn_cast<UnaryOperator>(E)) {
      const Expr *Operand = UO->getSubExpr()->IgnoreParens();
      return UO->getOpcode() == UO_AddrOf &&
             !isa<ArraySubscriptExpr>(Operand) &&
             isAddressNonNull(Operand, State);
    }
    if (const auto *CO = dyn_cast<ConditionalOperator>(E))
      return isNonNull(CO->getTrueExpr(), State) &&
             isNonNull(CO->getFalseExpr(), State);
    if (isa<CXXThisExpr>(E))
      return true;
    std::optional<unsigned> P = placeOf(E);
    return P && State.test(*P);
  }

  /// \returns whether the address of the glvalue \p E is non-null in
  /// \p State: not that of a weak declaration, nor of what a pointer points
  /// to (`&*p`, `&p[i]`, only as non-null as `p`; in C not even dereferences
  /// that would have been undefined), but for `&p->m` where `p` is non-null.
  bool isAddressNonNull(const Expr *E, const llvm::BitVector &State) const {
    while (true) {
      E = E->IgnoreParenImpCasts();
      if (const auto *ME = dyn_cast<MemberExpr>(E)) {
        if (ME->isArrow())
          return isNonNull(ME->getBase(), State);
        E = ME->getBase();
        continue;
      }
      if (const auto *ASE = dyn_cast<ArraySubscriptExpr>(E)) {
        if (!ASE->getBase()->IgnoreParenImpCasts()->getType()->isArrayType())
          return false;
        E = ASE->getBase();
        continue;
      }
      if (const auto *CO = dyn_cast<ConditionalOperator>(E))
        return isAddressNonNull(CO->getTrueExpr(), State) &&
               isAddressNonNull(CO->getFalseExpr(), State);
      if (isa<UnaryOperator>(E))
        return false;
      const auto *DRE = dyn_cast<DeclRefExpr>(E);
      return !DRE || !DRE->getDecl()->isWeak();
    }
  }

  void transfer(llvm::BitVector &State, const CFGElement &Elem, bool Record) {
    std::optional<CFGStmt> CS = Elem.getAs<CFGStmt>();
    // The other elements the CFG has (destructors, cleanup functions, member
    // initializers) run code or store into the object.
    if (!CS) {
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
          if (Record) {
            (State.test(*P) ? Result.Dereferences : MaybeNull).insert(E);
          }
          // Had it been null, the dereference would have been undefined.
          State.set(*P);
        }
    }
    // The places assigned or declared, with whether their value is non-null
    // in the state before. A place assigned is non-null until something may
    // write it again.
    llvm::SmallVector<std::pair<unsigned, bool>, 1> Assigned;
    if (const auto *BO = dyn_cast<BinaryOperator>(S);
        BO && BO->getOpcode() == BO_Assign)
      if (std::optional<unsigned> P = placeOf(BO->getLHS()))
        Assigned.push_back({*P, isNonNull(BO->getRHS(), State)});
    // Assigning a smart pointer (`u = std::make_unique<T>()`), or resetting
    // it to a pointer (`u.reset(new T)`).
    if (const auto *Op = dyn_cast<CXXOperatorCallExpr>(S);
        Op && Op->getOperator() == OO_Equal && Op->getNumArgs() == 2)
      if (std::optional<unsigned> P = placeOf(Op->getArg(0));
          P && isFollowedSmartPointer(Op->getArg(0)->getType(), &K))
        Assigned.push_back({*P, isNonNullSmartPointer(Op->getArg(1), State)});
    if (const auto *Call = dyn_cast<CXXMemberCallExpr>(S)) {
      const CXXMethodDecl *MD = Call->getMethodDecl();
      if (MD && isTrackedSmartPointer(MD->getParent()) && MD->getIdentifier() &&
          MD->getName() == "reset" && Call->getNumArgs() >= 1 &&
          Call->getArg(0)->getType()->isPointerType())
        if (std::optional<unsigned> P =
                placeOf(Call->getImplicitObjectArgument()))
          Assigned.push_back({*P, isNonNull(Call->getArg(0), State)});
    }
    if (const auto *DS = dyn_cast<DeclStmt>(S))
      for (const Decl *D : DS->decls())
        if (const auto *VD = dyn_cast<VarDecl>(D)) {
          auto It = Index.find({VD, nullptr});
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
    if (DestroysTemporaries.contains(S))
      State.reset(Memory);
  }

  /// \returns whether the standard smart pointer \p E, initializing or
  /// assigned to another, is non-null in \p State: what `std::make_unique`
  /// and the like return (they throw rather than return null), or one
  /// constructed from a non-null pointer (`std::unique_ptr<T>(new T)`).
  bool isNonNullSmartPointer(const Expr *E,
                             const llvm::BitVector &State) const {
    E = E->IgnoreImplicit();
    if (const auto *Cast = dyn_cast<CXXFunctionalCastExpr>(E))
      E = Cast->getSubExpr()->IgnoreImplicit();
    // `std::shared_ptr<T>(p, deleter)` holds `p`.
    if (const auto *Construct = dyn_cast<CXXConstructExpr>(E)) {
      if (!isFollowedSmartPointer(Construct->getType(), &K) ||
          Construct->getNumArgs() == 0)
        return false;
      const Expr *Arg = Construct->getArg(0);
      // From one of the configuration that is never null (`RefPtr(Ref)`).
      if (K.kindOf(Arg->getType()->getAsCXXRecordDecl()).NeverNull)
        return true;
      return Arg->getType()->isPointerType() && isNonNull(Arg, State);
    }
    const auto *Call = dyn_cast<CallExpr>(E);
    const FunctionDecl *Callee = Call ? Call->getDirectCallee() : nullptr;
    return Callee && Callee->isInStdNamespace() && Callee->getIdentifier() &&
           isTrackedSmartPointer(Call->getType()) &&
           llvm::is_contained({"make_unique", "make_shared", "allocate_shared",
                               "make_unique_for_overwrite",
                               "make_shared_for_overwrite"},
                              Callee->getName());
  }

  /// Forgets what \p S may change: what a call, or a store, may write, or the
  /// variable it assigns or declares.
  void forgetWritten(llvm::BitVector &State, const Stmt *S) const {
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
      // A store to a local variable only changes the places rooted at it;
      // any other may change any place in memory.
      const auto *DRE = dyn_cast<DeclRefExpr>(ignoreParenNoOpCasts(Target));
      const auto *VD = DRE ? dyn_cast<VarDecl>(DRE->getDecl()) : nullptr;
      if (VD)
        forgetRootedAt(State, VD);
      if (!VD || !VD->hasLocalStorage() || VD->getType()->isReferenceType())
        State.reset(Memory);
      return;
    }
    if (const auto *DS = dyn_cast<DeclStmt>(S))
      for (const Decl *D : DS->decls())
        if (const auto *VD = dyn_cast<VarDecl>(D))
          forgetRootedAt(State, VD);
  }

  void forgetRootedAt(llvm::BitVector &State, const VarDecl *VD) const {
    if (auto It = OfRoot.find(VD); It != OfRoot.end())
      State.reset(It->second);
  }

  /// \returns whether \p Call is known not to write memory: a builtin that
  /// does not (`__builtin_expect`, `std::move`), or an observer or a
  /// comparison of standard smart pointers.
  bool writesNoMemory(const CallExpr *Call) const {
    // A builtin returning nothing only matters for an effect (a memory
    // barrier, say), as may those of a target.
    if (unsigned ID = Call->getBuiltinCallee())
      return !Ctx.BuiltinInfo.isTSBuiltin(ID) &&
             !Call->getType()->isVoidType() &&
             (Ctx.BuiltinInfo.isConst(ID) || Ctx.BuiltinInfo.isPure(ID));
    const auto *Op = dyn_cast<CXXOperatorCallExpr>(Call);
    return isSmartPointerObserver(
               dyn_cast_or_null<CXXMethodDecl>(Call->getDirectCallee()), &K) ||
           (Op && isSmartPointerComparison(Op, &K));
  }

  /// Applies what taking the true or false branch of \p B tells about the
  /// pointer tested by its condition.
  void refine(llvm::BitVector &State, const CFGBlock &B, bool TrueBranch) {
    const Expr *Cond = getBranchCondition(B);
    if (!Cond)
      return;
    // The temporaries of the condition of a statement are destroyed before
    // it branches: what the condition shows only holds for the variables
    // only their assignments change.
    const Stmt *Term = B.getTerminatorStmt();
    const Expr *Full = nullptr;
    if (const auto *If = dyn_cast<IfStmt>(Term))
      Full = If->getCond();
    else if (const auto *While = dyn_cast<WhileStmt>(Term))
      Full = While->getCond();
    else if (const auto *Do = dyn_cast<DoStmt>(Term))
      Full = Do->getCond();
    else if (const auto *For = dyn_cast<ForStmt>(Term))
      Full = For->getCond();
    const auto *Cleanups = dyn_cast_or_null<ExprWithCleanups>(Full);
    bool Destroys = Cleanups && DestroysTemporaries.contains(
                                    Cleanups->getSubExpr()->IgnoreParens());
    if (Destroys)
      State.reset(Memory);
    refineCondition(State, Cond, TrueBranch, /*OnlyPrivate=*/Destroys);
  }

  /// Applies what \p Cond being \p Truth tells, only to the variables only
  /// their assignments change if \p OnlyPrivate. Where the operands of
  /// `a && b` (or of `a || b`, false) were evaluated in blocks that join
  /// before the branch on the whole condition (`if (!(p && p->f()))`), what
  /// each tests and dereferences is applied too, but only to those
  /// variables: what is in memory, a later operand may change.
  void refineCondition(llvm::BitVector &State, const Expr *Cond, bool Truth,
                       bool OnlyPrivate) {
    // The branch on which the tested pointer is non-null.
    bool NonNullBranch = true;
    Cond = peelCondition(Cond, NonNullBranch, &K);
    // A comparison, built-in or of smart pointers, with null.
    std::optional<BinaryOperatorKind> Opcode;
    const Expr *LHS = nullptr, *RHS = nullptr;
    if (const auto *BO = dyn_cast<BinaryOperator>(Cond)) {
      Opcode = BO->getOpcode();
      LHS = BO->getLHS();
      RHS = BO->getRHS();
    } else if (const auto *Op = dyn_cast<CXXOperatorCallExpr>(Cond);
               Op && Op->getNumArgs() == 2 &&
               isSmartPointerComparison(Op, &K)) {
      Opcode = Op->getOperator() == OO_EqualEqual ? BO_EQ : BO_NE;
      LHS = Op->getArg(0);
      RHS = Op->getArg(1);
    }
    bool IsTrue = Truth == NonNullBranch;
    if (Opcode &&
        ((*Opcode == BO_LAnd && IsTrue) || (*Opcode == BO_LOr && !IsTrue))) {
      // What an operand assigns (`p && (p = nullptr, c)`) is what the
      // assignment left, whatever the operands test or dereference.
      llvm::SmallVector<std::pair<unsigned, bool>, 2> Assigned;
      forEachAssigned(
          Cond, [&](unsigned P) { Assigned.push_back({P, State.test(P)}); });
      for (const Expr *Operand : {LHS, RHS}) {
        markDereferenced(State, Operand);
        refineCondition(State, Operand, IsTrue, /*OnlyPrivate=*/true);
      }
      for (auto [P, Value] : Assigned)
        State[P] = Value;
      return;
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
    if (P && Truth == NonNullBranch && (!OnlyPrivate || Places[*P].Private))
      State.set(*P);
  }

  /// Calls \p F with each place \p E assigns (not in a lambda or block).
  void forEachAssigned(const Expr *E,
                       llvm::function_ref<void(unsigned)> F) const {
    llvm::SmallVector<const Stmt *, 8> Worklist{E};
    while (!Worklist.empty()) {
      const Stmt *S = Worklist.pop_back_val();
      if (!S || isa<LambdaExpr, BlockExpr>(S))
        continue;
      const Expr *Target = nullptr;
      if (const auto *BO = dyn_cast<BinaryOperator>(S);
          BO && BO->getOpcode() == BO_Assign)
        Target = BO->getLHS();
      else if (const auto *Op = dyn_cast<CXXOperatorCallExpr>(S);
               Op && Op->getOperator() == OO_Equal && Op->getNumArgs() == 2)
        Target = Op->getArg(0);
      if (Target)
        if (std::optional<unsigned> P = placeOf(Target))
          F(*P);
      llvm::append_range(Worklist, S->children());
    }
  }

  /// Marks the variables only their assignments change that \p E certainly
  /// dereferences as non-null: not in what it may not evaluate (the right
  /// operand of `&&` and `||`, the arms of `?:`), nor in a lambda.
  void markDereferenced(llvm::BitVector &State, const Expr *E) {
    llvm::SmallVector<const Stmt *, 8> Worklist{E};
    while (!Worklist.empty()) {
      const Stmt *S = Worklist.pop_back_val();
      if (!S || isa<LambdaExpr, BlockExpr>(S))
        continue;
      if (const auto *Sub = dyn_cast<Expr>(S))
        if (auto Site = Sites.find(Sub); Site != Sites.end())
          if (std::optional<unsigned> P = placeOf(Site->second);
              P && Places[*P].Private)
            State.set(*P);
      if (const auto *BO = dyn_cast<BinaryOperator>(S);
          BO && BO->isLogicalOp()) {
        Worklist.push_back(BO->getLHS());
        continue;
      }
      if (const auto *CO = dyn_cast<AbstractConditionalOperator>(S)) {
        Worklist.push_back(CO->getCond());
        continue;
      }
      llvm::append_range(Worklist, S->children());
    }
  }

  const FunctionDecl *FD;
  const DereferenceSites &Sites;
  llvm::SmallSetVector<const Expr *, 8> Values;
  ASTContext &Ctx;
  llvm::function_ref<bool(const Expr *)> IsDeclaredNonNull;
  const SmartPointerKnowledge &K;
  llvm::DenseSet<const VarDecl *> PrivateVariables;
  std::vector<Place> Places;
  std::map<std::pair<const void *, const void *>, unsigned> Index;
  mutable llvm::DenseMap<
      std::pair<const CXXRecordDecl *, const CXXRecordDecl *>, bool>
      AmbiguousBases;
  /// The places in memory, and those rooted at each variable.
  llvm::BitVector Memory;
  llvm::DenseMap<const VarDecl *, llvm::BitVector> OfRoot;
  NonNullResults Result;
  llvm::DenseSet<const Expr *> MaybeNull;
  llvm::DenseSet<const Expr *> MaybeNullValues;
  /// The values evaluated in the body analyzed.
  llvm::DenseSet<const Expr *> Evaluated;
  /// The full expressions at whose end destructors of temporaries may write
  /// memory (destroysTemporaries), without parentheses, as the CFG has them.
  llvm::DenseSet<const Stmt *> DestroysTemporaries;
};

/// A forward must-analysis over the CFG of one function: which integer
/// variables are nonzero at each point. It only tracks the automatic
/// variables of the function that are only read or assigned
/// (TrackableVariableFinder), as NonNullAnalysis does, which only their
/// assignments change.
class NonZeroAnalysis {
public:
  NonZeroAnalysis(const FunctionDecl *FD, const DereferenceSites &Sites,
                  ASTContext &Ctx)
      : FD(FD), Sites(Sites), Ctx(Ctx) {}

  llvm::DenseSet<const Expr *> run() {
    if (!FD || !FD->doesThisDeclarationHaveABody() || Sites.empty())
      return {};
    TrackableVariableFinder Finder(isIntegerCandidate, nullptr);
    Finder.TraverseDecl(FD);
    for (auto [VD, Trackable] : Finder.Variables)
      if (Trackable)
        Index.try_emplace(VD, Index.size());
    if (llvm::none_of(Sites, [this](const auto &Site) {
          return variableOf(Site.second).has_value();
        }))
      return {};

    CFG::BuildOptions Options;
    Options.setAllAlwaysAdd();
    Options.AddInitializers = true;
    std::unique_ptr<CFG> Graph =
        CFG::buildCFG(FD, FD->getBody(), &Ctx, Options);
    if (!Graph)
      return {};
    solveMustDataflow(
        *Graph, Index.size(),
        [this](llvm::BitVector &State, const CFGElement &Elem, bool Record) {
          transfer(State, Elem, Record);
        },
        [this](llvm::BitVector &State, const CFGBlock &B, bool TrueBranch) {
          refine(State, B, TrueBranch);
        });
    // A site that appears more than once must be nonzero at each.
    for (const Expr *E : MaybeZero)
      Result.erase(E);
    return std::move(Result);
  }

private:
  /// \returns the index of the tracked variable \p E reads, if it is one:
  /// once parentheses and the implicit conversions that keep an integer
  /// nonzero are stripped (reading it, and converting it to an integer type
  /// at least as wide; a narrowing conversion may give 0). An unscoped
  /// enumeration is an integer like any other.
  std::optional<unsigned> variableOf(const Expr *E) const {
    while (true) {
      E = E->IgnoreParens();
      const auto *ICE = dyn_cast<ImplicitCastExpr>(E);
      if (!ICE || !(ICE->getCastKind() == CK_LValueToRValue ||
                    ICE->getCastKind() == CK_NoOp ||
                    (ICE->getCastKind() == CK_IntegralCast &&
                     Ctx.getIntWidth(ICE->getType()) >=
                         Ctx.getIntWidth(ICE->getSubExpr()->getType()))))
        break;
      E = ICE->getSubExpr();
    }
    const auto *DRE = dyn_cast<DeclRefExpr>(E);
    const auto *VD = DRE ? dyn_cast<VarDecl>(DRE->getDecl()) : nullptr;
    auto It = VD ? Index.find(VD) : Index.end();
    if (It == Index.end())
      return std::nullopt;
    return It->second;
  }

  /// \returns whether the integer \p E is nonzero in \p State: a nonzero
  /// constant, or a tracked variable that is.
  bool isNonZero(const Expr *E, const llvm::BitVector &State) const {
    Expr::EvalResult Value;
    if (!E->isValueDependent() && E->EvaluateAsInt(Value, Ctx))
      return !Value.Val.getInt().isZero();
    std::optional<unsigned> V = variableOf(E);
    return V && State.test(*V);
  }

  /// \returns whether \p E is an integer constant expression of value 0.
  bool isZero(const Expr *E) const {
    Expr::EvalResult Value;
    return !E->isValueDependent() && E->EvaluateAsInt(Value, Ctx) &&
           Value.Val.getInt().isZero();
  }

  void transfer(llvm::BitVector &State, const CFGElement &Elem, bool Record) {
    std::optional<CFGStmt> CS = Elem.getAs<CFGStmt>();
    if (!CS)
      return;
    const Stmt *S = CS->getStmt();
    if (const auto *E = dyn_cast<Expr>(S))
      if (auto Site = Sites.find(E); Site != Sites.end())
        if (std::optional<unsigned> V = variableOf(Site->second)) {
          if (Record)
            (State.test(*V) ? Result : MaybeZero).insert(E);
          // Had it been zero, the division would have been undefined.
          State.set(*V);
        }
    if (const auto *BO = dyn_cast<BinaryOperator>(S);
        BO && BO->getOpcode() == BO_Assign)
      if (std::optional<unsigned> V = variableOf(BO->getLHS()))
        State[*V] = isNonZero(BO->getRHS(), State);
    if (const auto *DS = dyn_cast<DeclStmt>(S))
      for (const Decl *D : DS->decls())
        if (const auto *VD = dyn_cast<VarDecl>(D))
          if (auto It = Index.find(VD); It != Index.end())
            State[It->second] =
                VD->getInit() && isNonZero(VD->getInit(), State);
  }

  /// Applies what taking the true or false branch of \p B tells about the
  /// variable tested by its condition: `b`, `b != 0`, `b == 0`, `b > 0`,
  /// `b < 0` (either way round), possibly negated.
  void refine(llvm::BitVector &State, const CFGBlock &B, bool TrueBranch) {
    const Expr *Cond = getBranchCondition(B);
    if (!Cond)
      return;
    // The branch on which the tested variable is nonzero.
    bool NonZeroBranch = true;
    Cond = peelCondition(Cond, NonZeroBranch);
    std::optional<unsigned> V;
    if (const auto *BO = dyn_cast<BinaryOperator>(Cond)) {
      // Either way round, `b < 0` and `0 > b` say the same.
      if (llvm::is_contained({BO_NE, BO_EQ, BO_GT, BO_LT}, BO->getOpcode())) {
        if (isZero(BO->getRHS()))
          V = variableOf(BO->getLHS());
        else if (isZero(BO->getLHS()))
          V = variableOf(BO->getRHS());
        if (BO->getOpcode() == BO_EQ)
          NonZeroBranch = !NonZeroBranch;
      }
    } else {
      V = variableOf(Cond);
    }
    if (V && TrueBranch == NonZeroBranch)
      State.set(*V);
  }

  const FunctionDecl *FD;
  const DereferenceSites &Sites;
  ASTContext &Ctx;
  llvm::DenseMap<const VarDecl *, unsigned> Index;
  llvm::DenseSet<const Expr *> Result;
  llvm::DenseSet<const Expr *> MaybeZero;
};

} // namespace

bool ssaf::isTrackedSmartPointer(const CXXRecordDecl *RD) {
  StringRef Class = getStdClassName(RD);
  if (Class == "shared_ptr")
    return true;
  if (Class != "unique_ptr")
    return false;
  // A `std::unique_ptr` whose deleter names another `pointer` type holds an
  // object whose operations may run any code.
  for (const NamedDecl *D :
       RD->lookup(&RD->getASTContext().Idents.get("pointer")))
    if (const auto *Pointer = dyn_cast<TypedefNameDecl>(D))
      return Pointer->getUnderlyingType()->isPointerType();
  return true;
}

bool ssaf::isTrackedSmartPointer(QualType T) {
  return isTrackedSmartPointer(T->getAsCXXRecordDecl());
}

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
                     const SmartPointerKnowledge &Pointers) {
  return NonNullAnalysis(FD, Sites, Values, Ctx, IsDeclaredNonNull, Pointers)
      .run();
}

llvm::DenseSet<const Expr *> ssaf::analyzeNonZero(const FunctionDecl *FD,
                                                  const DereferenceSites &Sites,
                                                  ASTContext &Ctx) {
  return NonZeroAnalysis(FD, Sites, Ctx).run();
}
