//===- UnsafetyScoreParameters.cpp ----------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Every variable of the function (and every global it assigns) gets the join
// of the origins of the values it is initialized or assigned with, computed
// to a fixpoint. A pointer variable used in any way other than being loaded,
// assigned, incremented, passed by const reference or forwarded may change
// unseen, so its origin is at most Derived. A variable of another type (an
// aggregate holding a pointer, say) depends on everything the expressions it
// is used in depend on, except where it is only loaded or, for a class, passed
// by const reference. A parameter starts as Exact: it is what the caller
// passed until it changes. A field of `this` the function assigns (or its
// constructor initializes) also gets what it is given, which a read of it
// joins. A fresh allocation is Independent, whatever it is given.
//
//===----------------------------------------------------------------------===//

#include "UnsafetyScoreParameters.h"
#include "UnsafetyScoreExtractionConfig.h"
#include "UnsafetyScoreLibrary.h"
#include "UnsafetyScoreUtils.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DynamicRecursiveASTVisitor.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/ExprObjC.h"
#include "clang/AST/StmtCXX.h"
#include "clang/Analysis/Analyses/LifetimeSafety/LifetimeAnnotations.h"
#include "clang/Basic/TargetInfo.h"
#include "clang/StaticAnalyzer/Checkers/WebKit/PtrTypesSemantics.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/MapVector.h"

using namespace clang;
using namespace ssaf;

bool ssaf::isReferenceCast(const FunctionDecl *FD) {
  return FD && (lifetimes::isStdReferenceCast(FD) || isStdOrWTFMove(FD));
}

void ssaf::noteUnaliasedResults(const Stmt *S,
                                llvm::DenseSet<const Expr *> &Unaliased) {
  auto Add = [&](const Stmt *Child) {
    if (const auto *E = dyn_cast_or_null<Expr>(Child))
      Unaliased.insert(E->IgnoreParens());
  };
  if (const auto *E = dyn_cast<Expr>(S)) {
    if (const auto *Cast = dyn_cast<CastExpr>(E)) {
      if (Cast->getCastKind() == CK_LValueToRValue ||
          Cast->getType()->isVoidType())
        Add(Cast->getSubExpr());
    } else if (const auto *BO = dyn_cast<BinaryOperator>(E);
               BO && BO->getOpcode() == BO_Comma) {
      Add(BO->getLHS());
      if (Unaliased.contains(BO))
        Add(BO->getRHS());
    } else if (Unaliased.contains(E)) {
      if (const auto *Full = dyn_cast<FullExpr>(E))
        Add(Full->getSubExpr());
      else if (const auto *CO = dyn_cast<ConditionalOperator>(E)) {
        Add(CO->getTrueExpr());
        Add(CO->getFalseExpr());
      }
    }
    return;
  }
  if (const auto *CS = dyn_cast<CompoundStmt>(S))
    for (const Stmt *Child : CS->body())
      Add(Child);
  else if (const auto *If = dyn_cast<IfStmt>(S)) {
    Add(If->getThen());
    Add(If->getElse());
  } else if (const auto *For = dyn_cast<ForStmt>(S)) {
    Add(For->getInit());
    Add(For->getInc());
    Add(For->getBody());
  } else if (const auto *While = dyn_cast<WhileStmt>(S))
    Add(While->getBody());
  else if (const auto *Do = dyn_cast<DoStmt>(S))
    Add(Do->getBody());
  else if (const auto *Range = dyn_cast<CXXForRangeStmt>(S))
    Add(Range->getBody());
  else if (const auto *Label = dyn_cast<LabelStmt>(S))
    Add(Label->getSubStmt());
  else if (const auto *Case = dyn_cast<SwitchCase>(S))
    Add(Case->getSubStmt());
  else if (const auto *Attributed = dyn_cast<AttributedStmt>(S))
    Add(Attributed->getSubStmt());
}

const FunctionProtoType *ssaf::getCalleePrototype(const CallExpr *Call) {
  if (const FunctionDecl *Callee = Call->getDirectCallee())
    return Callee->getType()->getAs<FunctionProtoType>();
  QualType T = Call->getCallee()->getType();
  if (const auto *P = T->getAs<PointerType>())
    T = P->getPointeeType();
  else if (const auto *B = T->getAs<BlockPointerType>())
    T = B->getPointeeType();
  else if (const auto *M = T->getAs<MemberPointerType>())
    T = M->getPointeeType();
  else if (T->isSpecificPlaceholderType(BuiltinType::BoundMember))
    T = Expr::findBoundMemberType(Call->getCallee());
  return T.isNull() ? nullptr : T->getAs<FunctionProtoType>();
}

ParameterOrigin ParameterOrigin::exact(unsigned Param, unsigned NumParams) {
  ParameterOrigin O{Exact, llvm::SmallBitVector(NumParams), false};
  O.Params.set(Param);
  return O;
}

void ParameterOrigin::join(const ParameterOrigin &Other) {
  if (Other.K == Bottom)
    return;
  if (Other.K == Constant) {
    if (K == Bottom)
      K = Constant;
    return;
  }
  if (K == Bottom || K == Constant) {
    *this = Other;
    return;
  }
  // A value of the function's own leaves what the caller provides as it is.
  if (Other.K == Independent) {
    Local |= K != Independent;
    return;
  }
  if (K == Independent) {
    *this = Other;
    Local = true;
    return;
  }
  Part = Part || Other.Part;
  Local = Local || Other.Local;
  if (K == Exact && Other.K == Exact && Params == Other.Params)
    return;
  if (Params.size() < Other.Params.size())
    Params.resize(Other.Params.size());
  llvm::SmallBitVector OtherParams = Other.Params;
  OtherParams.resize(Params.size());
  K = Derived;
  Params |= OtherParams;
  Closure |= Other.Closure;
}

void ParameterOrigin::downgrade() {
  if (K == Exact)
    K = Derived;
}

std::optional<unsigned> ParameterOrigin::getParam() const {
  if (!dependsOnCaller() || Params.count() != 1)
    return std::nullopt;
  return Params.find_first();
}

namespace {

/// \returns whether \p RD (a base of it, or a member subobject) declares a
/// mutable field, which its const member functions may change. \p Known
/// caches the answers.
bool hasMutableFields(const CXXRecordDecl *RD,
                      llvm::DenseMap<const CXXRecordDecl *, bool> &Known) {
  RD = RD ? RD->getDefinition() : nullptr;
  if (!RD)
    return true;
  if (auto It = Known.find(RD); It != Known.end())
    return It->second;
  auto Has = [&](QualType T) {
    T = QualType(T->getBaseElementTypeUnsafe(), 0);
    return T->isRecordType() &&
           hasMutableFields(T->getAsCXXRecordDecl(), Known);
  };
  bool Result = llvm::any_of(RD->fields(),
                             [&](const FieldDecl *F) {
                               return F->isMutable() || Has(F->getType());
                             }) ||
                llvm::any_of(RD->bases(), [&](const CXXBaseSpecifier &Base) {
                  return !Base.getType()->isRecordType() || Has(Base.getType());
                });
  Known[RD] = Result;
  return Result;
}

/// \returns the function whose code \p V is a variable of, looking through
/// blocks.
const DeclContext *getOwner(const VarDecl *V) {
  const DeclContext *DC = V->getDeclContext();
  while (isa<BlockDecl>(DC))
    DC = DC->getParent();
  return DC;
}

/// \returns \p E without parentheses and the conversions that keep the
/// value of a pointer (or the object a glvalue designates).
const Expr *stripValuePreserving(const Expr *E) {
  while (true) {
    E = E->IgnoreParens();
    if (const auto *EWC = dyn_cast<ExprWithCleanups>(E)) {
      E = EWC->getSubExpr();
      continue;
    }
    if (const auto *MTE = dyn_cast<MaterializeTemporaryExpr>(E)) {
      E = MTE->getSubExpr();
      continue;
    }
    if (const auto *BTE = dyn_cast<CXXBindTemporaryExpr>(E)) {
      E = BTE->getSubExpr();
      continue;
    }
    if (const auto *OVE = dyn_cast<OpaqueValueExpr>(E);
        OVE && OVE->getSourceExpr()) {
      E = OVE->getSourceExpr();
      continue;
    }
    if (const auto *Call = dyn_cast<CallExpr>(E);
        Call && Call->getNumArgs() == 1 &&
        isReferenceCast(Call->getDirectCallee())) {
      E = Call->getArg(0);
      continue;
    }
    if (const auto *Cast = dyn_cast<CastExpr>(E)) {
      switch (Cast->getCastKind()) {
      case CK_NoOp:
      case CK_LValueToRValue:
      case CK_BitCast:
      case CK_DerivedToBase:
      case CK_UncheckedDerivedToBase:
      case CK_BaseToDerived:
      case CK_AddressSpaceConversion:
        E = Cast->getSubExpr();
        continue;
      default:
        break;
      }
    }
    return E;
  }
}

} // namespace

class ParameterOrigins::Impl {
public:
  Impl(const FunctionDecl *FD, const SmartPointerKnowledge *Config)
      : FD(FD), Config(Config) {
    if (!FD)
      return;
    NumParams = FD->getNumParams();
    if (const auto *MD = dyn_cast<CXXMethodDecl>(FD)) {
      IsLambda = MD->getParent()->isLambda();
      HasThis = !IsLambda && MD->isImplicitObjectMemberFunction();
    }
    for (auto [I, Param] : llvm::enumerate(FD->parameters()))
      Vars[Param].Entry = exactParams(I);
    if (FD->doesThisDeclarationHaveABody()) {
      Scanner(*this).TraverseDecl(const_cast<FunctionDecl *>(FD));
      if (const auto *Ctor = dyn_cast<CXXConstructorDecl>(FD))
        for (const CXXCtorInitializer *Init : Ctor->inits())
          if (const FieldDecl *F = Init->getMember();
              F && Init->isWritten() && Init->getInit()) {
            Fields[F].Sources.push_back({Init->getInit(), sourceUse(F)});
            Initialized.insert(F);
          }
    }
    // A fixpoint: origins only go up (a source may trace lower once what it
    // reads is higher: an object that is no longer exactly a parameter's is
    // traced by what it mentions), and the lattice is finite. A variable
    // that is Constant before all of its values are seen may be the caller's
    // after: only once that is decided does a call given only Constants
    // return a value of the function's own (mentionsCaller), which only adds
    // Independent to what the others trace.
    for (auto &[V, Info] : Vars)
      Origins[V] = Info.Entry;
    solve();
    ConstantsKnown = true;
    auto IsConstant = [](const auto &Entry) {
      return Entry.second.K == ParameterOrigin::Constant;
    };
    if (llvm::any_of(Origins, IsConstant) ||
        llvm::any_of(FieldOrigins, IsConstant))
      solve();
  }

  ParameterOrigin trace(const Expr *E) const {
    return orIndependent(traceValue(E));
  }
  ParameterOrigin traceObjectOf(const Expr *E) const {
    return orIndependent(traceObject(E));
  }

private:
  void solve() {
    bool Changed = true;
    while (Changed) {
      Changed = false;
      for (auto &[V, Info] : Vars) {
        ParameterOrigin O = Info.Entry;
        for (auto [Source, Use] : Info.Sources)
          O.join(traceSource(Source, Use));
        if (Info.Downgrade)
          O.downgrade();
        O.join(Origins[V]);
        if (!(O == Origins[V])) {
          Origins[V] = std::move(O);
          Changed = true;
        }
      }
      for (auto &[F, Info] : Fields) {
        ParameterOrigin O;
        for (auto [Source, Use] : Info.Sources)
          O.join(traceSource(Source, Use));
        O.join(FieldOrigins[F]);
        if (!(O == FieldOrigins[F])) {
          FieldOrigins[F] = std::move(O);
          Changed = true;
        }
      }
    }
  }

  /// How a variable depends on an expression.
  enum class SourceUse : uint8_t {
    /// It is given the value of the expression.
    Value,
    /// It is a reference bound to the object the expression designates.
    Object,
    /// It depends on the expression in another way.
    Mentions,
  };

  struct VarInfo {
    ParameterOrigin Entry;
    /// The expressions it depends on, and how.
    llvm::SmallVector<std::pair<const Expr *, SourceUse>, 2> Sources;
    bool Downgrade = false;
  };

  /// \returns the origin \p Source gives a variable that uses it as \p Use.
  /// A reference bound to exactly the object a parameter designates (`T &r
  /// = *p;`, `Base &self = *this;`) is that parameter's, as a reference
  /// parameter is; one bound to anything else mentions it.
  ParameterOrigin traceSource(const Expr *Source, SourceUse Use) const {
    switch (Use) {
    case SourceUse::Value:
      return traceValue(Source);
    case SourceUse::Object:
      if (ParameterOrigin O = traceObject(Source);
          O.K == ParameterOrigin::Exact)
        return O;
      return mentions(Source);
    case SourceUse::Mentions:
      return mentions(Source);
    }
    llvm_unreachable("unknown source use");
  }

  VarInfo &info(const VarDecl *V) {
    auto [It, Inserted] = Vars.try_emplace(V);
    // Other functions may change a global.
    if (Inserted && V->hasGlobalStorage()) {
      It->second.Entry = ParameterOrigin::independent();
      It->second.Downgrade = true;
    }
    return It->second;
  }

  ParameterOrigin exactParams(unsigned I) const {
    return ParameterOrigin::exact(I, NumParams + HasThis);
  }

  static SourceUse sourceUse(const FieldDecl *F) {
    QualType T = F->getType();
    return isPointerLike(T) || isViewType(T) ? SourceUse::Value
                                             : SourceUse::Mentions;
  }

  /// \returns the field of `this` that \p E designates (a part of), reached
  /// without a pointer but `this` (`this->f`, `(*this).f`), in a member
  /// function or in a lambda capturing `this`.
  const FieldDecl *getThisField(const Expr *E) const {
    if (!HasThis && !IsLambda)
      return nullptr;
    auto IsThis = [](const Expr *E) {
      return isa<CXXThisExpr>(E->IgnoreParenImpCasts());
    };
    while (true) {
      const auto *ME = dyn_cast<MemberExpr>(E->IgnoreParenImpCasts());
      if (!ME)
        return nullptr;
      const Expr *Base = ME->getBase()->IgnoreParenImpCasts();
      const auto *Deref = dyn_cast<UnaryOperator>(Base);
      if (ME->isArrow() ? IsThis(Base)
                        : Deref && Deref->getOpcode() == UO_Deref &&
                              IsThis(Deref->getSubExpr()))
        return dyn_cast<FieldDecl>(ME->getMemberDecl());
      if (ME->isArrow())
        return nullptr;
      E = Base;
    }
  }

  /// \returns the origin of `this`: the implicit object parameter, or the
  /// captures of a lambda.
  ParameterOrigin traceThis() const {
    if (IsLambda)
      return ParameterOrigin::closure();
    return HasThis ? exactParams(NumParams) : ParameterOrigin::independent();
  }

  static ParameterOrigin constant() {
    return {ParameterOrigin::Constant, {}, false};
  }

  static ParameterOrigin orIndependent(ParameterOrigin O) {
    if (O.K == ParameterOrigin::Bottom || O.K == ParameterOrigin::Constant)
      return ParameterOrigin::independent();
    return O;
  }

  bool isOwn(const VarDecl *V) const {
    return FD && V->hasLocalStorage() &&
           getOwner(V) == static_cast<const DeclContext *>(FD);
  }

  /// Whether the analysis follows the values of \p V.
  bool isFollowed(const VarDecl *V) const {
    return isOwn(V) || V->hasGlobalStorage();
  }

  ParameterOrigin traceVar(const DeclRefExpr *DRE) const {
    const auto *V = dyn_cast<VarDecl>(DRE->getDecl());
    if (!V)
      return ParameterOrigin::independent();
    if (IsLambda &&
        (DRE->refersToEnclosingVariableOrCapture() || V->isInitCapture()))
      return ParameterOrigin::closure();
    auto It = Origins.find(V);
    if (It == Origins.end())
      return ParameterOrigin::independent();
    return It->second;
  }

  ParameterOrigin traceValue(const Expr *E) const {
    E = stripValuePreserving(E);
    if (const auto *DRE = dyn_cast<DeclRefExpr>(E))
      return traceVar(DRE);
    if (const auto *Cast = dyn_cast<CastExpr>(E)) {
      if (Cast->getCastKind() == CK_ArrayToPointerDecay)
        return traceObject(Cast->getSubExpr());
      if (Cast->getCastKind() == CK_NullToPointer)
        return constant();
      if (Cast->getCastKind() == CK_FunctionToPointerDecay)
        return ParameterOrigin::independent();
      return mentions(E);
    }
    if (const auto *UO = dyn_cast<UnaryOperator>(E)) {
      if (UO->getOpcode() == UO_AddrOf)
        return traceObject(UO->getSubExpr());
      if (UO->isIncrementDecrementOp())
        return traceValue(UO->getSubExpr());
      return mentions(E);
    }
    if (const auto *BO = dyn_cast<BinaryOperator>(E)) {
      switch (BO->getOpcode()) {
      case BO_Add:
      case BO_Sub: {
        const Expr *Ptr = BO->getLHS(), *Offset = BO->getRHS();
        if (!Ptr->getType()->isPointerType())
          std::swap(Ptr, Offset);
        if (Ptr->getType()->isPointerType() &&
            Offset->getType()->isIntegerType())
          return traceValue(Ptr);
        return mentions(E);
      }
      case BO_Assign:
        return traceValue(BO->getRHS());
      case BO_AddAssign:
      case BO_SubAssign:
        return traceValue(BO->getLHS());
      case BO_Comma:
        return traceValue(BO->getRHS());
      default:
        return mentions(E);
      }
    }
    if (const auto *CO = dyn_cast<AbstractConditionalOperator>(E)) {
      ParameterOrigin O = traceValue(CO->getTrueExpr());
      O.join(traceValue(CO->getFalseExpr()));
      return O;
    }
    if (isa<CXXThisExpr>(E))
      return traceThis();
    if (isa<CXXNullPtrLiteralExpr, GNUNullExpr, IntegerLiteral>(E) ||
        isStaticStorage(E))
      return constant();
    // A default argument is what its expression is (`= nullptr` a Constant).
    if (const auto *Default = dyn_cast<CXXDefaultArgExpr>(E))
      return traceValue(Default->getExpr());
    if (isFreshAllocation(E))
      return ParameterOrigin::independent();
    if (isa<CallExpr>(E))
      if (std::optional<ParameterOrigin> O = traceLifetimeBound(E))
        return *O;
    if (const Expr *Viewed = getViewed(E))
      return traceValue(Viewed);
    return mentions(E);
  }

  /// \returns what the view \p E is a copy of, or the pointer a view of the
  /// standard library is constructed from (which it views), if it is one.
  static const Expr *getViewed(const Expr *E) {
    if (const auto *Cast = dyn_cast<ImplicitCastExpr>(E);
        Cast && Cast->getCastKind() == CK_ConstructorConversion)
      E = stripValuePreserving(Cast->getSubExpr());
    const auto *Construct = dyn_cast<CXXConstructExpr>(E);
    if (!Construct || Construct->getNumArgs() == 0 ||
        !isViewType(Construct->getType()))
      return nullptr;
    const CXXConstructorDecl *Ctor = Construct->getConstructor();
    const Expr *Arg = Construct->getArg(0);
    if (Construct->getNumArgs() == 1 && Ctor->isCopyOrMoveConstructor() &&
        (Ctor->isDefaulted() || Ctor->getParent()->isInStdNamespace()))
      return Arg;
    if (Ctor->getParent()->isInStdNamespace() &&
        Arg->getType()->isPointerType())
      return Arg;
    return nullptr;
  }

  /// \returns the origin of the result of the call \p E (a pointer, or a
  /// view) if the lifetime safety analysis propagates the borrows of its
  /// arguments for `lifetimebound` parameters (or of its object) into it, and
  /// that of those arguments is one Exact parameter: then it is that
  /// parameter's, trusting the annotations of the callee.
  std::optional<ParameterOrigin> traceLifetimeBound(const Expr *E) const {
    lifetimes::FunctionCallInfo Info(E);
    if (!Info.FD ||
        !(E->getType()->isPointerType() || isViewType(E->getType())))
      return std::nullopt;
    std::optional<ParameterOrigin> Result;
    for (unsigned I = 0; I < Info.Args.size(); ++I) {
      if (!lifetimes::getTrackedArgInfo(Info.FD, Info.Args, I))
        continue;
      const Expr *Arg = Info.Args[I];
      // The object of a method is the object an expression designates, or
      // what the pointer it is called through points to; a pointer or
      // reference argument is the pointer, or the object it designates.
      ParameterOrigin O;
      if (Arg->getType()->isPointerType() && !Arg->isGLValue())
        O = traceValue(Arg);
      else if (Arg->isGLValue())
        O = traceObject(Arg);
      else
        return std::nullopt;
      if (O.K != ParameterOrigin::Exact ||
          (Result && Result->Params != O.Params))
        return std::nullopt;
      // What an accessor of `this` returns (`span8()`) is a part of the
      // object, storage of its own, not the whole object; but a view's
      // value is what it views, and a pointer to the object's class or a
      // class related to it (`self()`) is the object.
      if (I == 0 && HasThis && lifetimes::hasImplicitObjectArg(*Info.FD) &&
          O.getParam() == NumParams) {
        QualType Object =
            cast<CXXMethodDecl>(Info.FD)->getFunctionObjectParameterType();
        const CXXRecordDecl *Class = Object->getAsCXXRecordDecl();
        const CXXRecordDecl *Pointee = E->getType()->getPointeeCXXRecordDecl();
        bool Whole =
            Class && Pointee && Pointee->hasDefinition() &&
            (declaresSameEntity(Class, Pointee) ||
             Class->isDerivedFrom(Pointee) || Pointee->isDerivedFrom(Class));
        if (!Whole && !isViewType(Object))
          O.Part = true;
      }
      if (!Result)
        Result = O;
      Result->join(O);
    }
    return Result;
  }

  ParameterOrigin traceObject(const Expr *E) const {
    E = stripValuePreserving(E);
    // A temporary is an object of its own, computed from what it mentions
    // when it is of class type: a copy of a parameter, or a construction
    // from one (`W(param)`, `JSValue::decode(param)`); Local if it is also
    // given something else (`W(param, heap())`).
    if (E->isPRValue())
      return E->getType()->isRecordType() ? mentions(E)
                                          : ParameterOrigin::independent();
    if (const auto *UO = dyn_cast<UnaryOperator>(E);
        UO && UO->getOpcode() == UO_Deref)
      return traceValue(UO->getSubExpr());
    if (const auto *ME = dyn_cast<MemberExpr>(E)) {
      // A reference member designates what it is loaded from the object to
      // refer to, not a part of the object.
      if (ME->getMemberDecl()->getType()->isReferenceType())
        return mentions(E);
      ParameterOrigin O = ME->isArrow() ? traceValue(ME->getBase())
                                        : traceObject(ME->getBase());
      O.Part |= O.K == ParameterOrigin::Exact &&
                isa<FieldDecl, IndirectFieldDecl>(ME->getMemberDecl());
      return O;
    }
    if (const auto *ASE = dyn_cast<ArraySubscriptExpr>(E))
      return traceValue(ASE->getBase());
    if (const auto *DRE = dyn_cast<DeclRefExpr>(E)) {
      const auto *V = dyn_cast<VarDecl>(DRE->getDecl());
      // The storage of a variable that is not a reference is its own.
      if (V && !V->getType()->isReferenceType() &&
          !(IsLambda && DRE->refersToEnclosingVariableOrCapture()))
        return ParameterOrigin::independent();
      return traceVar(DRE);
    }
    if (isa<CXXThisExpr, CompoundLiteralExpr, StringLiteral>(E))
      return ParameterOrigin::independent();
    return mentions(E);
  }

  /// \returns whether some variable \p S reads, or `this`, depends on what
  /// the caller provides; a variable without a value (yet) may, and one only
  /// given Constants may until that is decided (ConstantsKnown), so that the
  /// fixpoint does not take a call given it for one given nothing.
  bool mentionsCaller(const Stmt *S) const {
    llvm::SmallVector<const Stmt *, 8> Worklist{S};
    while (!Worklist.empty()) {
      S = Worklist.pop_back_val();
      if (!S || isa<LambdaExpr, CXXDefaultArgExpr, CXXDefaultInitExpr>(S))
        continue;
      if (const auto *DRE = dyn_cast<DeclRefExpr>(S)) {
        ParameterOrigin::Kind K = traceVar(DRE).K;
        if (K != ParameterOrigin::Independent &&
            !(ConstantsKnown && K == ParameterOrigin::Constant))
          return true;
      }
      if (isa<CXXThisExpr>(S) && traceThis().dependsOnCaller())
        return true;
      llvm::append_range(Worklist, S->children());
    }
    return false;
  }

  /// \returns what anything in \p E depends on, at most Derived: the
  /// parameters the variables it reads are of (but integer variables of the
  /// function's own, as an index or a size), Local if it reads one of the
  /// function's own or calls something given none of them (`heap()`; what a
  /// call given one returns, `lookup(p)`, `p->get()`, is taken to be reached
  /// through it). Constant if it reads only Constants, calls nothing and
  /// takes no address; nothing (Bottom) if it also reads a variable without
  /// a value (yet). A default argument or member initializer is what its
  /// expression is, with the object it initializes for `this`.
  ParameterOrigin mentions(const Expr *E) const {
    ParameterOrigin O;
    bool ReadsNoValue = false;
    auto Join = [&](const ParameterOrigin &Other) {
      ReadsNoValue |= Other.K == ParameterOrigin::Bottom;
      O.join(Other);
    };
    // Each with whether it is in a default member initializer.
    llvm::SmallVector<std::pair<const Stmt *, bool>, 8> Worklist{{E, false}};
    while (!Worklist.empty()) {
      auto [S, InDefaultInit] = Worklist.pop_back_val();
      if (!S)
        continue;
      // A part that cannot hold a pointer (a `bool`, a `float`, an integer
      // narrower than a pointer: a size, a flag, `w.frequencyClass()`) adds
      // nothing the value may be reached through.
      if (const auto *Part = dyn_cast<Expr>(S);
          Part && S != E && !Part->isGLValue() &&
          cannotHoldPointer(Part->getType()))
        continue;
      // The address of an object is that of its storage.
      if (const auto *UO = dyn_cast<UnaryOperator>(S);
          UO && UO->getOpcode() == UO_AddrOf) {
        Join(traceObject(UO->getSubExpr()));
        continue;
      }
      // An integer variable of the function's own (an index, a size computed
      // from a parameter: `first(n)`) is not what the value is reached
      // through; an integer parameter (an encoded value) is.
      if (const auto *DRE = dyn_cast<DeclRefExpr>(S);
          DRE && isa<VarDecl>(DRE->getDecl())) {
        QualType T = DRE->getType();
        if (!(T->isArithmeticType() || T->isEnumeralType()) ||
            isa<ParmVarDecl>(DRE->getDecl()))
          Join(traceVar(DRE));
      }
      if (isa<CXXThisExpr>(S))
        Join(InDefaultInit ? ParameterOrigin::independent() : traceThis());
      // A field of `this` the function assigns has what it is given too, so
      // that storing a parameter there does not hide what depends on it;
      // one the constructor initializes has nothing else.
      if (const auto *ME = dyn_cast<MemberExpr>(S); ME && !InDefaultInit)
        if (const FieldDecl *F = getThisField(ME))
          if (auto It = FieldOrigins.find(F); It != FieldOrigins.end()) {
            Join(It->second);
            if (Initialized.contains(F))
              continue;
          }
      // What `new` gives is the function's own; so is what a call returns
      // unless the caller provides some of what it is given, and a fresh
      // allocation, whatever its size.
      if (isFreshAllocation(S)) {
        Join(ParameterOrigin::independent());
        continue;
      }
      if (isStaticStorage(S))
        continue;
      if (isa<CXXNewExpr>(S) ||
          (isa<CallExpr, ObjCMessageExpr>(S) && !mentionsCaller(S)))
        Join(ParameterOrigin::independent());
      // The body of a lambda in it is code of another function.
      if (const auto *L = dyn_cast<LambdaExpr>(S)) {
        for (const Expr *Init : L->capture_inits())
          Worklist.push_back({Init, InDefaultInit});
        continue;
      }
      if (const auto *Default = dyn_cast<CXXDefaultArgExpr>(S))
        Worklist.push_back({Default->getExpr(), InDefaultInit});
      if (const auto *Default = dyn_cast<CXXDefaultInitExpr>(S))
        Worklist.push_back({Default->getExpr(), true});
      for (const Stmt *Child : S->children())
        Worklist.push_back({Child, InDefaultInit});
    }
    if (O.K == ParameterOrigin::Bottom && !ReadsNoValue)
      return constant();
    O.downgrade();
    return O;
  }

  /// Collects the values given to the variables.
  class Scanner : public ConstDynamicRecursiveASTVisitor {
  public:
    explicit Scanner(Impl &I) : I(I) {}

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

    bool TraverseInitListExpr(const InitListExpr *E) override {
      return traverseSemanticForm(*this, E);
    }

    bool TraverseLambdaExpr(const LambdaExpr *L) override {
      Lambdas.push_back(L);
      bool Result = ConstDynamicRecursiveASTVisitor::TraverseLambdaExpr(L);
      Lambdas.pop_back();
      return Result;
    }

    bool VisitStmt(const Stmt *S) override {
      noteUnaliasedResults(S, Unaliased);
      return true;
    }

    bool VisitVarDecl(const VarDecl *V) override {
      if (!I.isOwn(V) || isa<ParmVarDecl>(V) || !V->getInit())
        return true;
      QualType T = V->getType();
      SourceUse Use = isPointerLike(T) || isViewType(T) ? SourceUse::Value
                      : T->isReferenceType()            ? SourceUse::Object
                                                        : SourceUse::Mentions;
      I.info(V).Sources.push_back({V->getInit(), Use});
      // Binding a const reference to a pointer does not let it change.
      if (const auto *Ref = V->getType()->getAs<ReferenceType>();
          Ref && Ref->getPointeeType().isConstQualified())
        allow(V->getInit());
      return true;
    }

    bool VisitImplicitCastExpr(const ImplicitCastExpr *ICE) override {
      if (ICE->getCastKind() == CK_LValueToRValue) {
        allow(ICE->getSubExpr());
        // Loading a field of a variable of class type reads it.
        const Expr *E = ICE->getSubExpr()->IgnoreParens();
        if (isa<MemberExpr>(E)) {
          while (const auto *ME = dyn_cast<MemberExpr>(E)) {
            if (ME->isArrow())
              return true;
            E = ME->getBase()->IgnoreParens();
          }
          if (isa<DeclRefExpr>(E) && E->getType()->isRecordType())
            Allowed.insert(E);
        }
      }
      return true;
    }

    // `__builtin_bit_cast` only reads the object it is given, as
    // `std::bit_cast` reads what its const reference parameter binds.
    bool VisitBuiltinBitCastExpr(const BuiltinBitCastExpr *BCE) override {
      allow(BCE->getSubExpr());
      return true;
    }

    // Discarding a variable (`(void)p`, `UNUSED_PARAM(p)`) only reads it.
    bool VisitCastExpr(const CastExpr *CE) override {
      if (CE->getCastKind() == CK_ToVoid)
        allow(CE->getSubExpr());
      return true;
    }

    bool VisitBinaryOperator(const BinaryOperator *BO) override {
      switch (BO->getOpcode()) {
      case BO_Assign:
        // Only an assignment to a variable (or a part of one) is seen as
        // giving it a value: one through a conditional, a comma or a
        // reference cast is not.
        if (const FieldDecl *F = I.getThisField(BO->getLHS()))
          I.Fields[F].Sources.push_back({BO->getRHS(), sourceUse(F)});
        if (const VarDecl *V = getRootVariable(BO->getLHS())) {
          bool Whole = isa<DeclRefExpr>(BO->getLHS()->IgnoreParens());
          if (I.isFollowed(V))
            I.info(V).Sources.push_back(
                {BO->getRHS(), Whole && isPointerLike(V->getType())
                                   ? SourceUse::Value
                                   : SourceUse::Mentions});
          if (resultIsUnaliased(BO))
            allow(BO->getLHS(), /*Writes=*/true);
        }
        break;
      case BO_AddAssign:
      case BO_SubAssign:
        if (const VarDecl *V = getRootVariable(BO->getLHS());
            V && I.isFollowed(V) &&
            !isa<DeclRefExpr>(BO->getLHS()->IgnoreParens()))
          I.info(V).Sources.push_back({BO->getRHS(), SourceUse::Mentions});
        if (resultIsUnaliased(BO))
          allow(BO->getLHS(), /*Writes=*/true);
        break;
      default:
        break;
      }
      return true;
    }

    bool VisitUnaryOperator(const UnaryOperator *UO) override {
      if (UO->isIncrementDecrementOp() && resultIsUnaliased(UO))
        allow(UO->getSubExpr(), /*Writes=*/true);
      return true;
    }

    bool VisitCallExpr(const CallExpr *Call) override {
      if (Call->getNumArgs() == 1 && isReferenceCast(Call->getDirectCallee()) &&
          Allowed.contains(Call))
        allow(Call->getArg(0), Written.contains(Call));
      allowConstReferenceArguments(Call, Call->getDirectCallee());
      // A const member function does not change the object (what a view
      // views), unless it may change a mutable field.
      if (const auto *MD =
              dyn_cast_or_null<CXXMethodDecl>(Call->getDirectCallee());
          MD && MD->isConst() && MD->isImplicitObjectMemberFunction() &&
          !hasMutableFields(MD->getParent(), I.MutableFields)) {
        const Expr *Object = nullptr;
        if (const auto *MCE = dyn_cast<CXXMemberCallExpr>(Call))
          Object = MCE->getImplicitObjectArgument();
        else if (isa<CXXOperatorCallExpr>(Call) && Call->getNumArgs())
          Object = Call->getArg(0);
        if (Object && !Object->getType()->isPointerType())
          allow(Object);
      }
      return true;
    }

    // A range-based for over a view of the library only calls its const
    // `begin()` and `end()`. Its implicit variables (the range and its
    // iterators), which are not traversed, have what they are given.
    bool VisitCXXForRangeStmt(const CXXForRangeStmt *S) override {
      for (const Stmt *Implicit :
           {S->getRangeStmt(), S->getBeginStmt(), S->getEndStmt()})
        if (const auto *DS = dyn_cast_or_null<DeclStmt>(Implicit))
          for (const Decl *D : DS->decls())
            if (const auto *V = dyn_cast<VarDecl>(D))
              VisitVarDecl(V);
      const Expr *Range = S->getRangeInit();
      if (Range && isViewType(Range->getType()))
        if (const CXXRecordDecl *RD = Range->getType()->getAsCXXRecordDecl();
            RD && RD->isInStdNamespace())
          allow(Range);
      return true;
    }

    bool VisitCXXConstructExpr(const CXXConstructExpr *Construct) override {
      allowConstReferenceArguments(Construct, Construct->getConstructor());
      return true;
    }

    bool VisitDeclRefExpr(const DeclRefExpr *DRE) override {
      const auto *V = dyn_cast<VarDecl>(DRE->getDecl());
      if (!V || !I.isFollowed(V))
        return true;
      bool Pointer = isPointerLike(V->getType());
      // A lambda that only reads a variable it captures by reference does
      // not change it; one that assigns it may, whenever it is called.
      bool Plain =
          Allowed.contains(DRE) &&
          !(DRE->refersToEnclosingVariableOrCapture() && Written.contains(DRE));
      // A lambda's copy of a variable is the lambda's: using it does not
      // change the variable.
      if (Plain ||
          (DRE->refersToEnclosingVariableOrCapture() && capturedByCopy(V)))
        return true;
      // A reference to an object other than a pointer is never rebound.
      if (!Pointer && V->getType()->isReferenceType())
        return true;
      // A use that may change it (through an alias, a non-const member
      // function) leaves what it was given computed some other way.
      VarInfo &Info = I.info(V);
      Info.Downgrade = true;
      if (FullExpression)
        Info.Sources.push_back({FullExpression, SourceUse::Mentions});
      return true;
    }

  private:
    /// \returns whether the result of the assignment or increment \p E
    /// does not designate what it changes afterwards.
    bool resultIsUnaliased(const Expr *E) const {
      return !E->isGLValue() || Unaliased.contains(E);
    }

    /// Passing a pointer by const reference does not let it change, nor does
    /// passing an object of class type (to its copy constructor, say).
    void allowConstReferenceArguments(const Expr *Call,
                                      const FunctionDecl *Callee) {
      if (!Callee)
        return;
      lifetimes::FunctionCallInfo Info(Call);
      for (auto [Index, Arg] : llvm::enumerate(Info.Args))
        if (const ParmVarDecl *Param =
                lifetimes::getParamForArg(*Callee, Index))
          if (const auto *Ref = Param->getType()->getAs<ReferenceType>();
              Ref && Ref->getPointeeType().isConstQualified() &&
              (Ref->getPointeeType()->isObjectPointerType() ||
               Ref->getPointeeType()->isRecordType()))
            allow(Arg);
    }

    /// Allows the use \p E (an operand of a comma, of a conditional glvalue
    /// in it); \p Writes if it changes what it designates.
    void allow(const Expr *E, bool Writes = false) {
      while (true) {
        E = ignoreParenNoOpCasts(E);
        const auto *BO = dyn_cast<BinaryOperator>(E);
        if (!BO || BO->getOpcode() != BO_Comma)
          break;
        E = BO->getRHS();
      }
      // A conditional glvalue is either of its operands.
      if (const auto *CO = dyn_cast<ConditionalOperator>(E)) {
        allow(CO->getTrueExpr(), Writes);
        allow(CO->getFalseExpr(), Writes);
      }
      Allowed.insert(E);
      if (Writes)
        Written.insert(E);
    }

    /// \returns whether the innermost lambda being traversed that captures
    /// \p V copies it.
    bool capturedByCopy(const VarDecl *V) const {
      for (const LambdaExpr *L : llvm::reverse(Lambdas))
        for (const LambdaCapture &C : L->captures())
          if (C.capturesVariable() && C.getCapturedVar() == V)
            return C.getCaptureKind() == LCK_ByCopy;
      return false;
    }

    Impl &I;
    llvm::SmallVector<const LambdaExpr *, 2> Lambdas;
    const Expr *FullExpression = nullptr;
    llvm::DenseSet<const Expr *> Allowed;
    /// Those of Allowed that change what they designate.
    llvm::DenseSet<const Expr *> Written;
    llvm::DenseSet<const Expr *> Unaliased;
  };

  /// \returns whether \p S is static storage, which nothing ends or frees,
  /// so no value of the function's own: a string literal, what an immediate
  /// function returns given nothing the caller provides, or what a static
  /// storage wrapper of the configuration makes of static storage
  /// (`"abc"_s`; not of a local buffer), or what is obtained from an object
  /// of a static storage type of the configuration (`lit.characters()`,
  /// whatever `lit` is; the object itself is followed as any).
  bool isStaticStorage(const Stmt *S) const {
    if (isa<StringLiteral>(S))
      return true;
    if (const auto *E = dyn_cast<Expr>(S);
        E && Config && !isa<DeclRefExpr>(E->IgnoreParenImpCasts()) &&
        Config->isFromStaticStorageType(E))
      return true;
    const auto *Call = dyn_cast<CallExpr>(S);
    const FunctionDecl *Callee = Call ? Call->getDirectCallee() : nullptr;
    if (!Callee)
      return false;
    if (Callee->isConsteval())
      return !mentionsCaller(Call);
    if (!Config || !Config->isStaticStorageWrapper(Callee))
      return false;
    if (isa<UserDefinedLiteral>(Call))
      return true;
    const Expr *Source = nullptr;
    if (const auto *Member = dyn_cast<CXXMemberCallExpr>(Call))
      Source = Member->getImplicitObjectArgument();
    else if (Call->getNumArgs())
      Source = Call->getArg(0);
    return Source && isStaticStorage(Source->IgnoreParenImpCasts());
  }

  bool isFreshAllocation(const Stmt *S) const {
    const auto *E = dyn_cast<Expr>(S);
    return E && (Config ? *Config : NoConfig).isFreshAllocation(E);
  }

  /// \returns whether a value of type \p T cannot hold a pointer: a `bool`,
  /// a floating-point value, or an integer (or enumeration) narrower than a
  /// pointer.
  bool cannotHoldPointer(QualType T) const {
    if (!FD || T.isNull() || T->isDependentType())
      return false;
    T = T.getCanonicalType();
    if (T->isBooleanType() || T->isRealFloatingType())
      return true;
    const ASTContext &Ctx = FD->getASTContext();
    return T->isIntegralOrEnumerationType() &&
           (!T->isEnumeralType() ||
            T->castAs<EnumType>()->getDecl()->isComplete()) &&
           Ctx.getIntWidth(T) <
               Ctx.getTargetInfo().getPointerWidth(LangAS::Default);
  }

  const FunctionDecl *FD;
  const SmartPointerKnowledge *Config;
  SmartPointerKnowledge NoConfig;
  unsigned NumParams = 0;
  bool IsLambda = false;
  /// Whether the function has an implicit object parameter, whose origin
  /// is numbered NumParams.
  bool HasThis = false;
  /// Whether the variables that are Constant stay so (see mentionsCaller).
  bool ConstantsKnown = false;
  /// Whether a class may change in a const member function
  /// (hasMutableFields).
  llvm::DenseMap<const CXXRecordDecl *, bool> MutableFields;
  llvm::MapVector<const VarDecl *, VarInfo> Vars;
  llvm::DenseMap<const VarDecl *, ParameterOrigin> Origins;
  /// The fields of `this` the function assigns (or its constructor
  /// initializes), with what they are given.
  llvm::MapVector<const FieldDecl *, VarInfo> Fields;
  llvm::DenseMap<const FieldDecl *, ParameterOrigin> FieldOrigins;
  /// The fields a constructor initializes, which have no value from before.
  llvm::DenseSet<const FieldDecl *> Initialized;
};

ParameterOrigins::ParameterOrigins(const FunctionDecl *FD,
                                   const SmartPointerKnowledge *Config)
    : I(std::make_unique<Impl>(FD, Config)) {}
ParameterOrigins::~ParameterOrigins() = default;
ParameterOrigins::ParameterOrigins(ParameterOrigins &&) = default;

ParameterOrigin ParameterOrigins::trace(const Expr *E) const {
  return I->trace(E);
}

ParameterOrigin ParameterOrigins::traceObject(const Expr *E) const {
  return I->traceObjectOf(E);
}
