//===- UnsafetyScoreNonNull.cpp -------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// A forward must-analysis over the CFG of one function: which pointer
// variables are non-null at each point. Only automatic variables that are
// read, or assigned by a full expression, are tracked, so neither aliasing
// nor the order of evaluation within an expression has to be considered.
//
// The CFG has no exception edges: catch handlers are not reachable from the
// entry, so they are analyzed as if reached in any state, and what follows a
// try block is joined with them.
//
//===----------------------------------------------------------------------===//

#include "UnsafetyScoreNonNull.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/DynamicRecursiveASTVisitor.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/StmtCXX.h"
#include "clang/Analysis/Analyses/PostOrderCFGView.h"
#include "clang/Analysis/CFG.h"
#include "clang/Analysis/FlowSensitive/DataflowWorklist.h"
#include "clang/Basic/Builtins.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/SetVector.h"
#include <optional>
#include <vector>

using namespace clang;
using namespace ssaf;

namespace {

/// Finds the automatic object pointers whose every reference reads them or is
/// the left-hand side of an assignment that is a full expression. Any other
/// reference (taking the address, binding a reference, capturing,
/// incrementing, assigning within a larger expression) disqualifies the
/// variable.
class TrackableVariableFinder : public ConstDynamicRecursiveASTVisitor {
public:
  /// The candidate variables, mapped to whether they can be tracked.
  llvm::MapVector<const VarDecl *, bool> Variables;

  bool VisitDeclRefExpr(const DeclRefExpr *DRE) override {
    const auto *VD = dyn_cast<VarDecl>(DRE->getDecl());
    if (!VD || !VD->hasLocalStorage() ||
        !VD->getType()->isObjectPointerType() ||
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
    if (BO->getOpcode() == BO_Assign && FullAssignments.contains(BO))
      allow(BO->getLHS());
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
    const auto *BO = dyn_cast<BinaryOperator>(E);
    if (!BO)
      return;
    if (BO->getOpcode() == BO_Comma) {
      markFullExpression(BO->getLHS());
      markFullExpression(BO->getRHS());
    } else if (BO->getOpcode() == BO_Assign) {
      FullAssignments.insert(BO);
    }
  }

  void allow(const Expr *E) {
    if (const auto *DRE = dyn_cast<DeclRefExpr>(E->IgnoreParens()))
      Allowed.insert(DRE);
  }

  llvm::DenseSet<const BinaryOperator *> FullAssignments;
  llvm::DenseSet<const DeclRefExpr *> Allowed;
};

class NonNullAnalysis {
public:
  NonNullAnalysis(const FunctionDecl *FD, const DereferenceSites &Sites,
                  llvm::ArrayRef<const Expr *> Values, ASTContext &Ctx,
                  llvm::function_ref<bool(const Expr *)> IsDeclaredNonNull)
      : FD(FD), Sites(Sites), Values(Values.begin(), Values.end()), Ctx(Ctx),
        IsDeclaredNonNull(IsDeclaredNonNull) {}

  NonNullResults run() {
    if (FD && FD->doesThisDeclarationHaveABody()) {
      TrackableVariableFinder Finder;
      Finder.TraverseDecl(FD);
      for (auto [VD, Trackable] : Finder.Variables)
        if (Trackable)
          Index.try_emplace(VD, Index.size());
    }
    analyzeBody();
    // What is not evaluated in the body analyzed (in a block, a default
    // argument, unreachable code) is only known to be non-null if it is
    // whatever the state.
    llvm::BitVector Unknown(Index.size());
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
  void analyzeBody() {
    // Without a tracked variable to know about, the state does not matter.
    if (Index.empty() ||
        (llvm::none_of(Values,
                       [this](const Expr *E) { return mentionsTracked(E); }) &&
         llvm::none_of(Sites, [this](const auto &Site) {
           return tracked(Site.second).has_value();
         })))
      return;

    CFG::BuildOptions Options;
    Options.setAllAlwaysAdd();
    std::unique_ptr<CFG> Graph =
        CFG::buildCFG(FD, FD->getBody(), &Ctx, Options);
    if (!Graph)
      return;

    std::vector<std::optional<llvm::BitVector>> In(Graph->getNumBlockIDs());
    In[Graph->getEntry().getBlockID()] = llvm::BitVector(Index.size());
    PostOrderCFGView PostOrder(Graph.get());
    ForwardDataflowWorklist Worklist(*Graph, &PostOrder);
    Worklist.enqueueBlock(&Graph->getEntry());
    // Nothing is known where an exception is caught.
    for (const CFGBlock *Try : Graph->try_blocks()) {
      In[Try->getBlockID()] = llvm::BitVector(Index.size());
      Worklist.enqueueBlock(Try);
    }
    while (const CFGBlock *B = Worklist.dequeue()) {
      llvm::BitVector State = *In[B->getBlockID()];
      for (const CFGElement &Elem : *B)
        if (std::optional<CFGStmt> S = Elem.getAs<CFGStmt>())
          transfer(State, S->getStmt(), /*Record=*/false);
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
        if (std::optional<CFGStmt> S = Elem.getAs<CFGStmt>())
          transfer(State, S->getStmt(), /*Record=*/true);
    }
  }

  /// \returns whether whether \p E is non-null may depend on the state: it
  /// names a tracked variable.
  bool mentionsTracked(const Expr *E) const {
    llvm::SmallVector<const Stmt *, 8> Worklist{E};
    while (!Worklist.empty()) {
      const Stmt *S = Worklist.pop_back_val();
      if (const auto *DRE = dyn_cast_or_null<DeclRefExpr>(S))
        if (const auto *VD = dyn_cast<VarDecl>(DRE->getDecl());
            VD && Index.contains(VD))
          return true;
      if (S)
        llvm::append_range(Worklist, S->children());
    }
    return false;
  }

  std::optional<unsigned> tracked(const Expr *E) const {
    const auto *DRE = dyn_cast<DeclRefExpr>(E->IgnoreParenImpCasts());
    if (!DRE)
      return std::nullopt;
    auto It = Index.find(dyn_cast<VarDecl>(DRE->getDecl()));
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
    std::optional<unsigned> Var = tracked(E);
    return Var && State.test(*Var);
  }

  void transfer(llvm::BitVector &State, const Stmt *S, bool Record) {
    if (const auto *E = dyn_cast<Expr>(S)) {
      if (Record && Values.contains(E)) {
        Evaluated.insert(E);
        (isNonNull(E, State) ? Result.Values : MaybeNullValues).insert(E);
      }
      auto Site = Sites.find(E);
      if (Site != Sites.end())
        if (std::optional<unsigned> Var = tracked(Site->second)) {
          if (Record)
            (State.test(*Var) ? Result.Dereferences : MaybeNull).insert(E);
          // Had it been null, the dereference would have been undefined.
          State.set(*Var);
        }
    }
    if (const auto *BO = dyn_cast<BinaryOperator>(S);
        BO && BO->getOpcode() == BO_Assign)
      if (std::optional<unsigned> Var = tracked(BO->getLHS()))
        State[*Var] = isNonNull(BO->getRHS(), State);
    if (const auto *DS = dyn_cast<DeclStmt>(S))
      for (const Decl *D : DS->decls())
        if (const auto *VD = dyn_cast<VarDecl>(D)) {
          auto It = Index.find(VD);
          if (It != Index.end())
            State[It->second] =
                VD->getInit() && isNonNull(VD->getInit(), State);
        }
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
    std::optional<unsigned> Var;
    if (const auto *BO = dyn_cast<BinaryOperator>(Cond);
        BO && BO->isEqualityOp()) {
      auto IsNull = [this](const Expr *E) {
        return E->isNullPointerConstant(Ctx, Expr::NPC_ValueDependentIsNotNull);
      };
      if (IsNull(BO->getRHS()))
        Var = tracked(BO->getLHS());
      else if (IsNull(BO->getLHS()))
        Var = tracked(BO->getRHS());
      if (BO->getOpcode() == BO_EQ)
        NonNullBranch = !NonNullBranch;
    } else {
      Var = tracked(Cond);
    }
    if (Var && TrueBranch == NonNullBranch)
      State.set(*Var);
  }

  const FunctionDecl *FD;
  const DereferenceSites &Sites;
  llvm::SmallSetVector<const Expr *, 8> Values;
  ASTContext &Ctx;
  llvm::function_ref<bool(const Expr *)> IsDeclaredNonNull;
  llvm::DenseMap<const VarDecl *, unsigned> Index;
  NonNullResults Result;
  llvm::DenseSet<const Expr *> MaybeNull;
  llvm::DenseSet<const Expr *> MaybeNullValues;
  /// The values evaluated in the body analyzed.
  llvm::DenseSet<const Expr *> Evaluated;
};

} // namespace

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
                     llvm::function_ref<bool(const Expr *)> IsDeclaredNonNull) {
  return NonNullAnalysis(FD, Sites, Values, Ctx, IsDeclaredNonNull).run();
}
