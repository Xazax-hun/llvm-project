//===- UnsafetyScoreExtractor.cpp -----------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Collects the obligations of every contributor in a translation unit.
//
//===----------------------------------------------------------------------===//

#include "SSAFAnalysesCommon.h"
#include "UnsafetyScoreLibrary.h"
#include "UnsafetyScoreLifetime.h"
#include "UnsafetyScoreNonNull.h"
#include "UnsafetyScoreSafeBuffers.h"
#include "UnsafetyScoreToolchain.h"
#include "UnsafetyScoreWebKit.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/DynamicRecursiveASTVisitor.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/ExprConcepts.h"
#include "clang/AST/TypeLoc.h"
#include "clang/Basic/Builtins.h"
#include "clang/Basic/SourceManager.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "clang/ScalableStaticAnalysis/Core/TUSummary/ExtractorRegistry.h"
#include "clang/ScalableStaticAnalysis/Core/TUSummary/TUSummaryExtractor.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/Support/Path.h"
#include <algorithm>
#include <memory>
#include <tuple>

using namespace clang;
using namespace ssaf;

namespace {

/// \returns whether \p E is an array, i.e. a pointer that is known to point to
/// a live object of known extent before it decays.
bool isArray(const Expr *E) {
  return E->IgnoreParenImpCasts()->getType()->isArrayType();
}

bool isThis(const Expr *E) {
  return isa<CXXThisExpr>(E->IgnoreParenBaseCasts());
}

/// \returns whether \p E is `p->` where `->` is an overloaded operator, whose
/// safety is that of the class providing it, as for an overloaded `*`.
bool isOverloadedArrow(const Expr *E) {
  const auto *Call = dyn_cast<CXXOperatorCallExpr>(E->IgnoreParenImpCasts());
  return Call && Call->getOperator() == OO_Arrow;
}

/// \returns whether evaluating \p VD's initializer is guaranteed to happen at
/// compile time, where undefined behavior is an error.
bool isConstantInitialized(const VarDecl *VD) {
  return VD->isConstexpr() || VD->hasAttr<ConstInitAttr>();
}

/// \returns whether the explicit cast \p CE removes a qualifier at any level
/// of indirection, as `const_cast<T *>(cp)` does.
bool castsAwayQualifiers(const ExplicitCastExpr *CE, const ASTContext &Ctx) {
  QualType From = CE->getSubExprAsWritten()->getType();
  QualType To = CE->getTypeAsWritten();
  // A cast to a reference type views its operand as an object of the
  // referenced type, so compare pointers to both.
  if (const auto *Ref = To->getAs<ReferenceType>()) {
    From = Ctx.getPointerType(From);
    To = Ctx.getPointerType(Ref->getPointeeType());
  } else if (From->isArrayType()) {
    From = Ctx.getArrayDecayedType(From);
  }
  From = Ctx.getCanonicalType(From);
  To = Ctx.getCanonicalType(To);
  while (Ctx.UnwrapSimilarTypes(From, To))
    if (!To.getQualifiers().compatiblyIncludes(From.getQualifiers(), Ctx))
      return true;
  return false;
}

/// \returns whether accessing an object of type \p From through a glvalue of
/// type \p To is allowed by the aliasing rules, as for the signed and
/// unsigned variants of the same integer type.
bool mayAlias(QualType To, QualType From, const ASTContext &Ctx) {
  if (To->isVoidType() || To->isCharType() || To->isStdByteType())
    return true;
  if (Ctx.hasSameUnqualifiedType(To, From))
    return true;
  auto IsPlainInteger = [](QualType T) {
    return T->isIntegerType() && !T->isEnumeralType() && !T->isBooleanType();
  };
  return IsPlainInteger(To) && IsPlainInteger(From) &&
         Ctx.getIntWidth(To) == Ctx.getIntWidth(From);
}

/// \returns whether a step of an explicit cast reinterprets the bits of its
/// operand or converts to a derived class without a check.
bool isUncheckedCastKind(const CastExpr *CE, const ASTContext &Ctx) {
  switch (CE->getCastKind()) {
  case CK_BitCast: {
    // Objective-C object and block pointers are not PointerTypes; messages to
    // them are checked by the runtime.
    QualType To = CE->getType();
    QualType From = CE->getSubExpr()->getType();
    if (!To->isPointerType() || !From->isPointerType())
      return false;
    return !mayAlias(To->getPointeeType(), From->getPointeeType(), Ctx);
  }
  case CK_LValueBitCast:
  case CK_IntegralToPointer:
  case CK_BaseToDerived:
  case CK_BaseToDerivedMemberPointer:
  case CK_ReinterpretMemberPointer:
    return true;
  default:
    return false;
  }
}

/// Collects the obligations of one contributor.
class ObligationCollector : public ConstDynamicRecursiveASTVisitor {
public:
  ObligationCollector(ASTContext &Ctx, TrapOracle &Traps,
                      LibraryChecks &Library, SafeBuffersModel &SafeBuffers,
                      LifetimeSafetyModel &Lifetimes, SaferCppModel &SaferCpp,
                      UnsafetyScoreEntitySummary &Out)
      : Ctx(Ctx), SM(Ctx.getSourceManager()), Traps(Traps), Library(Library),
        SafeBuffers(SafeBuffers), Lifetimes(Lifetimes), SaferCpp(SaferCpp),
        Out(Out) {
    ShouldVisitTemplateInstantiations = true;
    ShouldVisitImplicitCode = false;
  }

  void collect(const NamedDecl *Contributor) {
    // The standard library and other system headers are not the code being
    // scored; their preconditions are charged where they are used.
    if (SM.isInSystemHeader(Contributor->getLocation()))
      return;
    // A local variable is charged in its enclosing function.
    if (const auto *VD = dyn_cast<VarDecl>(Contributor);
        VD && VD->isLocalVarDecl())
      return;
    const auto *FD = dyn_cast<FunctionDecl>(Contributor);
    if (FD && FD->isImmediateFunction())
      return;
    Root = Contributor;
    Traps.enter(Contributor);
    NullObligations.clear();
    LifetimeObligations.clear();
    FullExpressionOf.clear();
    CallOn.clear();
    TraverseDecl(Contributor);
    if (!FD)
      return;
    DereferenceSites Sites;
    for (auto [Site, Pointer, Index] : NullObligations)
      Sites.try_emplace(Site, Pointer);
    llvm::DenseSet<const Expr *> NonNull =
        findNonNullDereferences(*FD, Sites, Ctx);
    for (auto [Site, Pointer, Index] : NullObligations)
      if (NonNull.contains(Site))
        Out.Obligations[Index].By = Mechanism::KnownNonNull;

    Sites.clear();
    for (auto [Site, Pointer, Index] : LifetimeObligations)
      Sites.try_emplace(Site, Pointer);
    const llvm::DenseSet<const Expr *> &Proven =
        Lifetimes.findProvenDereferences(*FD, Sites);
    for (auto [Site, Pointer, Index] : LifetimeObligations)
      if (Proven.contains(Site))
        Out.Obligations[Index].By = Mechanism::LifetimeSafety;

    // What WebKit's checkers would decide matters only for what nothing
    // else decides.
    for (auto [Site, Pointer, Index] : LifetimeObligations)
      if (Out.Obligations[Index].By == Mechanism::None)
        SaferCpp.decide(
            *FD,
            {Site, Pointer, FullExpressionOf.lookup(Site), CallOn.lookup(Site)},
            Out.Obligations[Index]);
  }

  // Tracks the full-expression being traversed: an expression whose parent
  // is not an expression.
  bool TraverseStmt(const Stmt *S) override {
    if (!S)
      return true;
    const Expr *Saved = FullExpression;
    if (!isa<Expr>(S))
      FullExpression = nullptr;
    else if (!FullExpression)
      FullExpression = cast<Expr>(S);
    bool Result = ConstDynamicRecursiveASTVisitor::TraverseStmt(S);
    FullExpression = Saved;
    return Result;
  }

  bool TraverseDecl(const Decl *D) override {
    if (!D)
      return true;
    // Nested functions, records and global variables (static data members)
    // are contributors of their own. Blocks are not, so they are charged to
    // the enclosing contributor.
    if (D != Root) {
      if (isa<FunctionDecl, RecordDecl, VarTemplateDecl>(D))
        return true;
      if (const auto *VD = dyn_cast<VarDecl>(D);
          VD && !VD->isLocalVarDeclOrParm())
        return true;
    }
    if (const auto *VD = dyn_cast<VarDecl>(D); VD && isConstantInitialized(VD))
      return true;
    // The Safe Buffers model reports the operations of the contributor, and
    // of the blocks and default member initializers that are charged to it,
    // before they are visited.
    if (D == Root || isa<BlockDecl, FieldDecl>(D))
      SafeBuffers.analyze(D);
    return ConstDynamicRecursiveASTVisitor::TraverseDecl(D);
  }

  // Default arguments are emitted where the function is called, and blocks
  // in functions of their own.
  bool TraverseParmVarDecl(const ParmVarDecl *D) override {
    ++EmittedElsewhere;
    bool Result = ConstDynamicRecursiveASTVisitor::TraverseParmVarDecl(D);
    --EmittedElsewhere;
    return Result;
  }
  bool TraverseBlockDecl(const BlockDecl *D) override {
    ++EmittedElsewhere;
    bool Result = ConstDynamicRecursiveASTVisitor::TraverseBlockDecl(D);
    --EmittedElsewhere;
    return Result;
  }

  // The body of a lambda belongs to its call operator, which is a contributor
  // of its own. Only the captures are initialized where the lambda appears.
  bool TraverseLambdaExpr(const LambdaExpr *L) override {
    for (const Expr *Init : L->capture_inits())
      if (!TraverseStmt(Init))
        return false;
    return true;
  }

  // An implicit loop copying an array (into a lambda capture or a structured
  // binding) stays within the bounds of the array.
  bool TraverseArrayInitLoopExpr(const ArrayInitLoopExpr *E) override {
    return TraverseStmt(E->getCommonExpr()->getSourceExpr());
  }

  // Unevaluated operands and constant expressions cannot have undefined
  // behavior at run time.
  bool TraverseDecltypeTypeLoc(DecltypeTypeLoc, bool) override { return true; }
  bool TraverseTypeOfExprTypeLoc(TypeOfExprTypeLoc, bool) override {
    return true;
  }
  bool TraverseConstantArrayTypeLoc(ConstantArrayTypeLoc TL, bool) override {
    return TraverseTypeLoc(TL.getElementLoc());
  }
  // The parameters are traversed for their default arguments, but the
  // exception specification is a constant expression.
  bool TraverseFunctionProtoTypeLoc(FunctionProtoTypeLoc TL, bool) override {
    for (const ParmVarDecl *Param : TL.getParams())
      if (!TraverseDecl(Param))
        return false;
    return TraverseTypeLoc(TL.getReturnLoc());
  }
  bool TraverseTemplateArgumentLoc(const TemplateArgumentLoc &) override {
    return true;
  }
  bool TraverseStaticAssertDecl(const StaticAssertDecl *) override {
    return true;
  }
  bool
  TraverseUnaryExprOrTypeTraitExpr(const UnaryExprOrTypeTraitExpr *) override {
    return true;
  }
  bool TraverseCXXNoexceptExpr(const CXXNoexceptExpr *) override {
    return true;
  }
  bool TraverseCXXTypeidExpr(const CXXTypeidExpr *E) override {
    return !E->isPotentiallyEvaluated() ||
           ConstDynamicRecursiveASTVisitor::TraverseCXXTypeidExpr(E);
  }
  bool TraverseRequiresExpr(const RequiresExpr *) override { return true; }
  bool TraverseConceptSpecializationExpr(
      const ConceptSpecializationExpr *) override {
    return true;
  }
  bool TraverseConstantExpr(const ConstantExpr *) override { return true; }
  bool TraverseGenericSelectionExpr(const GenericSelectionExpr *E) override {
    if (E->isResultDependent())
      return true;
    return TraverseStmt(E->getResultExpr());
  }
  bool TraverseCallExpr(const CallExpr *E) override {
    if (E->getBuiltinCallee() == Builtin::BI__builtin_constant_p)
      return true;
    return ConstDynamicRecursiveASTVisitor::TraverseCallExpr(E);
  }

  // Only one branch of `if constexpr` and of `if consteval` runs at run time.
  bool TraverseIfStmt(const IfStmt *S) override {
    if (S->isConsteval())
      return TraverseStmt(S->isNegatedConsteval() ? S->getThen()
                                                  : S->getElse());
    std::optional<const Stmt *> Taken = S->getNondiscardedCase(Ctx);
    if (!Taken)
      return ConstDynamicRecursiveASTVisitor::TraverseIfStmt(S);
    return TraverseStmt(S->getInit()) && TraverseStmt(*Taken);
  }

  bool VisitUnaryOperator(const UnaryOperator *UO) override {
    const Expr *Sub = UO->getSubExpr();
    SourceLocation Loc = UO->getOperatorLoc();
    switch (UO->getOpcode()) {
    case UO_AddrOf: {
      // In C, `&*p` and `&p[i]` do not access the object.
      const Expr *Operand = Sub->IgnoreParens();
      if (!Ctx.getLangOpts().CPlusPlus &&
          (isa<ArraySubscriptExpr>(Operand) ||
           (isa<UnaryOperator>(Operand) &&
            cast<UnaryOperator>(Operand)->getOpcode() == UO_Deref)))
        NotAccessed.insert(Operand);
      break;
    }
    case UO_Deref:
      // The null sanitizer checks `*p` where it is loaded or stored.
      if (Sub->getType()->isObjectPointerType() && !isArray(Sub) &&
          !isThis(Sub))
        addDereference(UO, Sub, Loc,
                       LoadedOrStored.contains(UO) &&
                           isCheckedAccess(UO->getType()) &&
                           trappedBy(SanitizerKind::Null, Loc));
      break;
    case UO_PreInc:
    case UO_PreDec:
    case UO_PostInc:
    case UO_PostDec: {
      QualType T = Sub->getType();
      if (T->isObjectPointerType()) {
        addBounds(UO, Loc);
        break;
      }
      // An operand narrower than int is incremented after promotion and
      // converted back, which does not overflow.
      if (!T->isSignedIntegerType())
        break;
      unsigned Computation =
          std::max(Ctx.getIntWidth(T), Ctx.getIntWidth(Ctx.IntTy));
      if (signedWidth(Sub) >= Computation)
        addOverflow(Loc, T);
      break;
    }
    case UO_Minus:
      if (UO->getType()->isSignedIntegerType() &&
          signedWidth(Sub) >= Ctx.getIntWidth(UO->getType()))
        addOverflow(Loc, UO->getType());
      break;
    default:
      break;
    }
    return true;
  }

  bool VisitBinaryOperator(const BinaryOperator *BO) override {
    const Expr *LHS = BO->getLHS();
    const Expr *RHS = BO->getRHS();
    // The type the operation is computed in, after promotions and the usual
    // arithmetic conversions.
    QualType Computation = BO->getType();
    if (BO->isAssignmentOp())
      LoadedOrStored.insert(LHS->IgnoreParens());
    if (const auto *CAO = dyn_cast<CompoundAssignOperator>(BO)) {
      Computation = CAO->getComputationResultType();
      // The result is converted back to the type of the left-hand side.
      if (Computation->isRealFloatingType() && LHS->getType()->isIntegerType())
        addConversion(BO->getOperatorLoc());
    }
    bool IsSigned = Computation->isSignedIntegerType();
    unsigned Width = IsSigned ? Ctx.getIntWidth(Computation) : 0;
    SourceLocation Loc = BO->getOperatorLoc();

    switch (BO->getOpcode()) {
    case BO_Add:
    case BO_Sub:
    case BO_AddAssign:
    case BO_SubAssign:
      if (LHS->getType()->isObjectPointerType() ||
          RHS->getType()->isObjectPointerType())
        addBounds(BO, Loc, arithmeticStaysInArray(BO));
      else if (IsSigned &&
               std::max(signedWidth(LHS), signedWidth(RHS)) >= Width)
        addOverflow(Loc, Computation, BO);
      break;
    case BO_Mul:
    case BO_MulAssign:
      if (IsSigned && signedWidth(LHS) + signedWidth(RHS) > Width)
        addOverflow(Loc, Computation, BO);
      break;
    case BO_Div:
    case BO_Rem:
    case BO_DivAssign:
    case BO_RemAssign:
      if (!Computation->isIntegerType())
        break;
      {
        std::optional<llvm::APSInt> Divisor = constantValue(RHS);
        if (!Divisor || Divisor->isZero())
          add(ObligationCategory::DivByZero, Loc,
              trappedBy(SanitizerKind::IntegerDivideByZero, Loc)
                  ? Mechanism::Sanitizer
                  : Mechanism::None);
        // INT_MIN / -1 overflows.
        if (IsSigned && signedWidth(LHS) >= Width &&
            (Divisor ? Divisor->isAllOnes() && Divisor->isSigned()
                     : RHS->IgnoreParenImpCasts()
                           ->getType()
                           ->isSignedIntegerType()))
          // -ftrapv does not check division.
          add(ObligationCategory::Overflow, Loc,
              trappedBySignedOverflowCheck(Computation, Loc, BO)
                  ? Mechanism::Sanitizer
                  : Mechanism::None);
        break;
      }
    case BO_Shl:
    case BO_Shr:
    case BO_ShlAssign:
    case BO_ShrAssign:
      if (Computation->isIntegerType() && mayShiftBadly(BO, Computation))
        // -fwrapv drops the check of the shifted value.
        add(ObligationCategory::Shift, Loc,
            !Ctx.getLangOpts().isSignedOverflowDefined() &&
                    trappedBy(SanitizerKind::ShiftBase |
                                  SanitizerKind::ShiftExponent,
                              Loc)
                ? Mechanism::Sanitizer
                : Mechanism::None);
      break;
    case BO_PtrMemI:
      if (!isThis(LHS))
        addDereference(BO, LHS, Loc, /*Trapped=*/false);
      [[fallthrough]];
    case BO_PtrMemD:
      // The member pointer may be null.
      add(ObligationCategory::Null, Loc);
      break;
    default:
      break;
    }
    return true;
  }

  bool VisitArraySubscriptExpr(const ArraySubscriptExpr *E) override {
    const Expr *Base = E->getBase();
    if (!Base->getType()->isObjectPointerType())
      return true;
    SourceLocation Loc = E->getRBracketLoc();
    Mechanism Bounds = indexesWithinArray(Base, E->getIdx(), /*Negate=*/false);
    // The bounds sanitizer checks indexing into an array of known size where
    // the element is loaded or stored (elsewhere it allows one past the
    // end), but not into one that may be a flexible array member.
    if (Bounds == Mechanism::None && arrayTypeOf(Base) &&
        LoadedOrStored.contains(E) &&
        !Base->IgnoreParenImpCasts()->isFlexibleArrayMemberLike(
            Ctx, Ctx.getLangOpts().getStrictFlexArraysLevel()) &&
        trappedBy(SanitizerKind::ArrayBounds, Loc))
      Bounds = Mechanism::Sanitizer;
    addBounds(E, Loc, Bounds);
    // The null sanitizer checks the address of the element, which is not null
    // when a null pointer is indexed by anything but zero.
    if (!isArray(Base))
      addDereference(E, Base, Loc, /*Trapped=*/false);
    return true;
  }

  bool VisitMemberExpr(const MemberExpr *E) override {
    const Expr *Base = E->getBase();
    // Naming a static member does not access the object.
    const ValueDecl *Member = E->getMemberDecl();
    const auto *Method = dyn_cast<CXXMethodDecl>(Member);
    bool IsField = isa<FieldDecl, IndirectFieldDecl>(Member);
    if (!E->isArrow()) {
      LoadedOrStored.insert(Base->IgnoreParens());
      return true;
    }
    if ((IsField || (Method && Method->isInstance())) &&
        Base->getType()->isObjectPointerType() && !isArray(Base) &&
        !isThis(Base) && !isOverloadedArrow(Base)) {
      // The null sanitizer checks the base of a field access.
      SourceLocation Loc = E->getOperatorLoc();
      addDereference(E, Base, Loc,
                     IsField &&
                         isCheckedAccess(Base->getType()->getPointeeType()) &&
                         trappedBy(SanitizerKind::Null, Loc));
    }
    return true;
  }

  // Remembers the dereference whose object a member call is called on, as
  // in `p->f()` and `(*p).f()`.
  bool VisitCXXMemberCallExpr(const CXXMemberCallExpr *Call) override {
    const auto *Callee =
        dyn_cast<MemberExpr>(Call->getCallee()->IgnoreParens());
    if (!Callee)
      return true;
    const Expr *Site = Callee;
    if (!Callee->isArrow()) {
      const auto *UO =
          dyn_cast<UnaryOperator>(Callee->getBase()->IgnoreParenImpCasts());
      if (!UO || UO->getOpcode() != UO_Deref)
        return true;
      Site = UO;
    }
    CallOn[Site] = Call;
    return true;
  }

  bool VisitCallExpr(const CallExpr *Call) override {
    // The location of an overloaded operator is that of the built-in one,
    // e.g. the `]` of a subscript, so the same template code has the same
    // keys whichever operator it instantiates with.
    const auto *Op = dyn_cast<CXXOperatorCallExpr>(Call);
    SourceLocation Loc = Op ? Op->getOperatorLoc() : Call->getExprLoc();
    if (!addLibraryPrecondition(Call, Loc))
      addSafeBuffersObligation(Call, Loc);
    return true;
  }

  bool VisitCXXConstructExpr(const CXXConstructExpr *Construct) override {
    if (!addLibraryPrecondition(Construct, Construct->getExprLoc()))
      addSafeBuffersObligation(Construct, Construct->getExprLoc());
    return true;
  }

  bool VisitCastExpr(const CastExpr *CE) override {
    if (CE->getCastKind() == CK_LValueToRValue)
      LoadedOrStored.insert(CE->getSubExpr()->IgnoreParens());
    if (CE->getCastKind() == CK_FloatingToIntegral)
      addConversion(CE->getExprLoc());
    return true;
  }

  bool VisitExplicitCastExpr(const ExplicitCastExpr *CE) override {
    // An explicit cast may be represented as a chain of implicit casts below
    // the one that is written, e.g. a C-style cast that also removes const.
    bool Unchecked = castsAwayQualifiers(CE, Ctx);
    const Expr *Written = CE->getSubExprAsWritten();
    for (const Expr *E = CE; !Unchecked && E != Written;) {
      const auto *Step = dyn_cast<CastExpr>(E);
      if (!Step)
        break;
      Unchecked = isUncheckedCastKind(Step, Ctx);
      E = Step->getSubExpr();
    }
    if (Unchecked)
      add(ObligationCategory::Cast, CE->getExprLoc());
    return true;
  }

private:
  /// \returns the value of the integer constant expression \p E, if it is one.
  std::optional<llvm::APSInt> constantValue(const Expr *E) const {
    Expr::EvalResult Result;
    if (E->isValueDependent() || !E->EvaluateAsInt(Result, Ctx))
      return std::nullopt;
    return Result.Val.getInt();
  }

  /// \returns the number of bits needed to represent every value the integer
  /// operand \p E may have as a signed integer, before it is promoted.
  unsigned signedWidth(const Expr *E) const {
    E = E->IgnoreParenImpCasts();
    QualType T = E->getType();
    if (!T->isIntegerType())
      return ~0u / 2;
    if (std::optional<llvm::APSInt> Value = constantValue(E))
      return Value->isSigned() ? Value->getSignificantBits()
                               : Value->getActiveBits() + 1;
    unsigned Width = Ctx.getIntWidth(T);
    if (const FieldDecl *BitField = E->getSourceBitField())
      Width = std::min(Width, BitField->getBitWidthValue());
    return T->isSignedIntegerOrEnumerationType() ? Width : Width + 1;
  }

  /// \returns whether the shift \p BO, computed in \p Computation, may shift
  /// by a negative amount or by at least the bit width, or, before C++20, may
  /// shift a signed value left into or past the sign bit.
  bool mayShiftBadly(const BinaryOperator *BO, QualType Computation) const {
    std::optional<llvm::APSInt> Amount = constantValue(BO->getRHS());
    if (!Amount || Amount->isNegative() ||
        Amount->getLimitedValue() >= Ctx.getIntWidth(Computation))
      return true;
    bool IsLeft = BO->getOpcode() == BO_Shl || BO->getOpcode() == BO_ShlAssign;
    return IsLeft && Computation->isSignedIntegerType() &&
           !Ctx.getLangOpts().CPlusPlus20;
  }

  /// \returns the type of \p E before it decays, if it is an array of known
  /// size.
  const ConstantArrayType *arrayTypeOf(const Expr *E) const {
    return Ctx.getAsConstantArrayType(E->IgnoreParenImpCasts()->getType());
  }

  /// \returns ConstantIndex if \p Base is an array of known size and
  /// \p Index (negated if \p Negate) is a constant that selects one of its
  /// elements. The bounds of the array are those of its type, which the cast
  /// and lifetime obligations of \p Base vouch for.
  Mechanism indexesWithinArray(const Expr *Base, const Expr *Index,
                               bool Negate) const {
    const ConstantArrayType *Array = arrayTypeOf(Base);
    std::optional<llvm::APSInt> Value = constantValue(Index);
    if (!Array || !Value)
      return Mechanism::None;
    // One more bit, so that it can be negated and compared as signed.
    llvm::APSInt Offset = Value->extend(Value->getBitWidth() + 1);
    Offset.setIsSigned(true);
    if (Negate)
      Offset = -Offset;
    llvm::APSInt Size(llvm::APInt(64, Array->getLimitedSize()),
                      /*isUnsigned=*/true);
    return !Offset.isNegative() && llvm::APSInt::compareValues(Offset, Size) < 0
               ? Mechanism::ConstantIndex
               : Mechanism::None;
  }

  /// \returns ConstantIndex if the pointer arithmetic \p BO offsets an array
  /// to one of its elements. The pointer one past the end is not accepted,
  /// since a dereference of it would not be charged a Bounds obligation.
  Mechanism arithmeticStaysInArray(const BinaryOperator *BO) const {
    const Expr *Ptr = BO->getLHS(), *Offset = BO->getRHS();
    if (!Ptr->getType()->isObjectPointerType())
      std::swap(Ptr, Offset);
    if (!Offset->getType()->isIntegerType())
      return Mechanism::None;
    return indexesWithinArray(Ptr, Offset,
                              /*Negate=*/BO->getOpcode() == BO_Sub ||
                                  BO->getOpcode() == BO_SubAssign);
  }

  /// Adds the obligation of \p E if it uses a standard library operation
  /// with a precondition.
  /// \returns whether it added a Bounds obligation.
  bool addLibraryPrecondition(const Expr *E, SourceLocation Loc) {
    std::optional<LibraryPrecondition> Pre = getLibraryPrecondition(E);
    if (!Pre)
      return false;
    if (Pre->Category != ObligationCategory::Bounds) {
      add(Pre->Category, Loc,
          Pre->Checkable && Library.stopsOnViolation(Pre->Callee)
              ? Mechanism::Hardening
              : Mechanism::None);
      return false;
    }
    Mechanism By = stdArrayIndexWithinBounds(E);
    if (By == Mechanism::None && Pre->Checkable &&
        Library.stopsOnViolation(Pre->Callee))
      By = Mechanism::Hardening;
    addBounds(E, Loc, By);
    return true;
  }

  /// Adds the Bounds obligation of \p E at \p Loc if the Safe Buffers model
  /// considers it unsafe and nothing else charges it, e.g. a call to
  /// `memcpy`. Raw pointer arithmetic and the standard library operations
  /// charged above are not charged again.
  void addSafeBuffersObligation(const Expr *E, SourceLocation Loc) {
    const SafeBuffersReport *R = SafeBuffers.lookup(E);
    if (R && !R->Charged)
      add(ObligationCategory::Bounds, Loc,
          R->Suppressed ? Mechanism::SafeBuffersOptOut : Mechanism::None);
  }

  /// Adds the Bounds obligation of the operation \p S, decided by \p By. If
  /// nothing decides it, it is suppressed when the developer suppressed the
  /// -Wunsafe-buffer-usage warning about \p S.
  void addBounds(const Stmt *S, SourceLocation Loc,
                 Mechanism By = Mechanism::None) {
    if (By == Mechanism::None) {
      const SafeBuffersReport *R = SafeBuffers.lookup(S);
      if (R && R->Suppressed)
        By = Mechanism::SafeBuffersOptOut;
    }
    add(ObligationCategory::Bounds, Loc, By);
  }

  /// \returns ConstantIndex if \p E indexes a `std::array` by a constant
  /// that selects one of its elements.
  Mechanism stdArrayIndexWithinBounds(const Expr *E) const {
    const auto *Op = dyn_cast<CXXOperatorCallExpr>(E);
    if (!Op || Op->getOperator() != OO_Subscript || Op->getNumArgs() != 2)
      return Mechanism::None;
    const auto *Spec = dyn_cast_or_null<ClassTemplateSpecializationDecl>(
        Op->getArg(0)->getType()->getAsCXXRecordDecl());
    if (!Spec || getStdClassName(Spec) != "array" ||
        Spec->getTemplateArgs().size() != 2 ||
        Spec->getTemplateArgs()[1].getKind() != TemplateArgument::Integral)
      return Mechanism::None;
    std::optional<llvm::APSInt> Index = constantValue(Op->getArg(1));
    llvm::APSInt Size = Spec->getTemplateArgs()[1].getAsIntegral();
    return Index && !Index->isNegative() &&
                   llvm::APSInt::compareValues(*Index, Size) < 0
               ? Mechanism::ConstantIndex
               : Mechanism::None;
  }

  static StringRef getStdClassName(const CXXRecordDecl *RD) {
    return RD->isInStdNamespace() && RD->getIdentifier() ? RD->getName() : "";
  }

  /// Adds the obligations of \p Site dereferencing \p Pointer. \p Trapped
  /// is whether the null sanitizer stops the program if it is null.
  void addDereference(const Expr *Site, const Expr *Pointer, SourceLocation Loc,
                      bool Trapped) {
    if (NotAccessed.contains(Site))
      return;
    if (add(ObligationCategory::Null, Loc,
            Trapped ? Mechanism::Sanitizer : Mechanism::None))
      NullObligations.push_back({Site, Pointer, Out.Obligations.size() - 1});
    // Blocks are analyzed on their own, so the analysis of the contributor
    // does not prove what they dereference.
    if (add(ObligationCategory::Lifetime, Loc) && !EmittedElsewhere) {
      FullExpressionOf[Site] = FullExpression;
      LifetimeObligations.push_back(
          {Site, Pointer, Out.Obligations.size() - 1});
    }
  }

  /// Adds the Overflow obligation of signed addition, subtraction,
  /// multiplication, negation or increment computed in \p T, unless -fwrapv
  /// defines them. \p BO is the operation, if it is binary.
  void addOverflow(SourceLocation Loc, QualType T,
                   const BinaryOperator *BO = nullptr) {
    if (Ctx.getLangOpts().isSignedOverflowDefined())
      return;
    Mechanism By = Mechanism::None;
    if (trappedBySignedOverflowCheck(T, Loc, BO))
      By = Mechanism::Sanitizer;
    // An excluded overflow pattern is not checked by -ftrapv either.
    else if (Traps.trappedByTrapv() &&
             !(BO && BO->hasExcludedOverflowPattern()))
      By = Mechanism::Trapv;
    add(ObligationCategory::Overflow, Loc, By);
  }

  /// \returns whether the signed-integer-overflow sanitizer stops the
  /// program when the operation \p BO (null for a unary one), computed in
  /// \p T at \p Loc, overflows.
  bool trappedBySignedOverflowCheck(QualType T, SourceLocation Loc,
                                    const BinaryOperator *BO) const {
    // Atomic compound assignments, excluded overflow patterns and ignored
    // types are not checked.
    if (BO && (BO->hasExcludedOverflowPattern() ||
               BO->getLHS()->getType()->isAtomicType()))
      return false;
    return !Ctx.isTypeIgnoredBySanitizer(SanitizerKind::SignedIntegerOverflow,
                                         T) &&
           trappedBy(SanitizerKind::SignedIntegerOverflow, Loc);
  }

  void addConversion(SourceLocation Loc) {
    add(ObligationCategory::Conversion, Loc,
        trappedBy(SanitizerKind::FloatCastOverflow, Loc) ? Mechanism::Sanitizer
                                                         : Mechanism::None);
  }

  /// \returns whether the sanitizer checks \p Kinds stop the program at
  /// \p Loc. Code that is emitted elsewhere than in the function it is
  /// written in (default arguments, blocks) is assumed not to be checked.
  bool trappedBy(SanitizerMask Kinds, SourceLocation Loc) const {
    return !EmittedElsewhere && Traps.trappedBySanitizer(Kinds, Loc);
  }

  /// \returns whether the null sanitizer checks loads and stores of an object
  /// of type \p T.
  static bool isCheckedAccess(QualType T) {
    return !T.isVolatileQualified() && !T->isAnyComplexType() &&
           !T->isArrayType() && !T->isAtomicType() &&
           T.getAddressSpace() == LangAS::Default;
  }

  /// \returns whether the obligation was added, i.e. it has a location.
  bool add(ObligationCategory Category, SourceLocation Loc,
           Mechanism By = Mechanism::None) {
    // Code written in a macro argument is attributed to where the argument
    // is written, and code in a macro body to where the macro is expanded,
    // so every expansion counts.
    Loc = SM.getFileLoc(Loc);
    if (Loc.isInvalid())
      return false;
    auto [FID, Offset] = SM.getDecomposedLoc(Loc);
    Obligation O{Category, fileIndex(FID), SM.getLineNumber(FID, Offset),
                 SM.getColumnNumber(FID, Offset)};
    O.Ordinal = Ordinals[{O.Category, O.File, O.Line, O.Column}]++;
    O.By = By;
    Out.Obligations.push_back(O);
    return true;
  }

  /// \returns the index of the file \p FID in Out.Files. A file included
  /// more than once has a single index, so its obligations are numbered by
  /// one ordinal sequence and stay distinct.
  unsigned fileIndex(FileID FID) {
    auto [It, Inserted] = FileIndices.try_emplace(FID, 0);
    if (!Inserted)
      return It->second;
    SmallString<256> Path;
    if (OptionalFileEntryRef FE = SM.getFileEntryRefForID(FID)) {
      Path = FE->getFileEntry().tryGetRealPathName();
      if (Path.empty()) {
        Path = FE->getName();
        llvm::sys::fs::make_absolute(Path);
      }
    } else {
      Path = SM.getBufferName(SM.getLocForStartOfFile(FID));
    }
    auto [PathIt, NewPath] = PathIndices.try_emplace(Path, Out.Files.size());
    if (NewPath)
      Out.Files.push_back(Path.str().str());
    return It->second = PathIt->second;
  }

  ASTContext &Ctx;
  const SourceManager &SM;
  TrapOracle &Traps;
  LibraryChecks &Library;
  SafeBuffersModel &SafeBuffers;
  LifetimeSafetyModel &Lifetimes;
  SaferCppModel &SaferCpp;
  UnsafetyScoreEntitySummary &Out;
  const NamedDecl *Root = nullptr;
  /// The Null obligations of the current contributor: the dereference, the
  /// pointer it dereferences, and the index of the obligation in Out.
  std::vector<std::tuple<const Expr *, const Expr *, size_t>> NullObligations;
  /// The Lifetime obligations of the current contributor, likewise.
  std::vector<std::tuple<const Expr *, const Expr *, size_t>>
      LifetimeObligations;
  /// The full-expression containing each dereference with a Lifetime
  /// obligation.
  llvm::DenseMap<const Expr *, const Expr *> FullExpressionOf;
  /// The member call each dereference is the object of, if any.
  llvm::DenseMap<const Expr *, const CXXMemberCallExpr *> CallOn;
  /// The full-expression being traversed, if any.
  const Expr *FullExpression = nullptr;
  /// Dereferences that do not access the object, as `*p` in C's `&*p`.
  llvm::DenseSet<const Expr *> NotAccessed;
  /// Expressions whose value is loaded, or that are stored to.
  llvm::DenseSet<const Expr *> LoadedOrStored;
  /// How many enclosing default arguments and blocks there are.
  unsigned EmittedElsewhere = 0;
  llvm::DenseMap<FileID, unsigned> FileIndices;
  llvm::StringMap<unsigned> PathIndices;
  llvm::DenseMap<std::tuple<ObligationCategory, unsigned, unsigned, unsigned>,
                 unsigned>
      Ordinals;
};

class UnsafetyScoreExtractor final : public TUSummaryExtractor {
public:
  using TUSummaryExtractor::TUSummaryExtractor;

private:
  void HandleTranslationUnit(ASTContext &Ctx) override {
    TrapOracle Traps(Ctx, SummaryBuilder.getCodeGenOptions());
    LibraryChecks Library(Ctx);
    SafeBuffersModel SafeBuffers(Ctx, SummaryBuilder.getPreprocessor());
    LifetimeSafetyModel Lifetimes(Ctx);
    SaferCppModel SaferCpp(Ctx);
    extractAndAddSummaries(
        *this, SummaryBuilder, Ctx,
        [&](const std::vector<const NamedDecl *> &Decls) {
          auto Summary = std::make_unique<UnsafetyScoreEntitySummary>();
          ObligationCollector Collector(Ctx, Traps, Library, SafeBuffers,
                                        Lifetimes, SaferCpp, *Summary);
          for (const NamedDecl *D : Decls)
            Collector.collect(D);
          return Summary;
        },
        UnsafetyScoreEntitySummary::Name);
  }
};

} // namespace

static TUSummaryExtractorRegistry::Add<UnsafetyScoreExtractor>
    RegisterExtractor(UnsafetyScoreEntitySummary::Name,
                      "Extract operations that may have undefined behavior");

namespace clang::ssaf {
// NOLINTNEXTLINE(misc-use-internal-linkage)
volatile int UnsafetyScoreExtractorAnchorSource = 0;
} // namespace clang::ssaf
