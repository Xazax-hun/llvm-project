//===- UnsafetyScoreUtils.cpp ---------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "UnsafetyScoreUtils.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/IgnoreExpr.h"
#include "clang/Analysis/Analyses/LifetimeSafety/LifetimeAnnotations.h"

using namespace clang;
using namespace ssaf;

static bool isImplicitCastOf(const Expr *E,
                             std::initializer_list<CastKind> Kinds) {
  const auto *ICE = dyn_cast<ImplicitCastExpr>(E);
  return ICE && llvm::is_contained(Kinds, ICE->getCastKind());
}

static Expr *ignoreFullExprSingleStep(Expr *E) {
  if (auto *FE = dyn_cast<FullExpr>(E))
    return FE->getSubExpr();
  return E;
}

const Expr *ssaf::ignoreParensAndFullExprs(const Expr *E) {
  return IgnoreExprNodes(E, IgnoreParensSingleStep, ignoreFullExprSingleStep);
}

const Expr *ssaf::ignoreParenNoOpCasts(const Expr *E) {
  return IgnoreExprNodes(E, IgnoreParensSingleStep, [](Expr *E) {
    return isImplicitCastOf(E, {CK_NoOp}) ? cast<CastExpr>(E)->getSubExpr() : E;
  });
}

Expr *ssaf::ignoreTemporarySingleStep(Expr *E) {
  if (auto *MTE = dyn_cast<MaterializeTemporaryExpr>(E))
    return MTE->getSubExpr();
  if (auto *BTE = dyn_cast<CXXBindTemporaryExpr>(E))
    return BTE->getSubExpr();
  if (isImplicitCastOf(E, {CK_NoOp, CK_ConstructorConversion}))
    return cast<CastExpr>(E)->getSubExpr();
  return ignoreFullExprSingleStep(E);
}

Expr *ssaf::ignoreCopySingleStep(Expr *E) {
  if (isImplicitCastOf(E, {CK_UserDefinedConversion}))
    return cast<CastExpr>(E)->getSubExpr();
  if (auto *Copy = dyn_cast<CXXConstructExpr>(E);
      Copy && Copy->getNumArgs() >= 1 &&
      Copy->getConstructor()->isCopyOrMoveConstructor())
    return Copy->getArg(0);
  return ignoreTemporarySingleStep(E);
}

const Expr *ssaf::ignoreTemporaries(const Expr *E) {
  return IgnoreExprNodes(E, IgnoreParensSingleStep, ignoreTemporarySingleStep);
}

const Expr *ssaf::ignoreSameObjectCasts(const Expr *E, bool SamePointer) {
  return IgnoreExprNodes(E, IgnoreParensSingleStep, [&](Expr *E) {
    if (isImplicitCastOf(
            E, {CK_NoOp, CK_DerivedToBase, CK_UncheckedDerivedToBase}) ||
        (SamePointer && isImplicitCastOf(E, {CK_LValueToRValue, CK_BitCast})))
      return cast<CastExpr>(E)->getSubExpr();
    return E;
  });
}

const ValueDecl *ssaf::getRootDecl(const Expr *E) {
  while (true) {
    E = E->IgnoreParenImpCasts();
    if (const auto *ME = dyn_cast<MemberExpr>(E); ME && !ME->isArrow())
      E = ME->getBase();
    else if (const auto *ASE = dyn_cast<ArraySubscriptExpr>(E);
             ASE &&
             ASE->getBase()->IgnoreParenImpCasts()->getType()->isArrayType())
      E = ASE->getBase();
    else if (const auto *DRE = dyn_cast<DeclRefExpr>(E))
      return DRE->getDecl();
    else
      return nullptr;
  }
}

const Expr *ssaf::getObjectArgument(const CallExpr *Call) {
  if (const auto *MCE = dyn_cast<CXXMemberCallExpr>(Call))
    return MCE->getImplicitObjectArgument();
  if (isa<CXXOperatorCallExpr>(Call) && Call->getNumArgs())
    return Call->getArg(0);
  return nullptr;
}

bool ssaf::anyOverridden(const CXXMethodDecl *MD,
                         llvm::function_ref<bool(const CXXMethodDecl *)> Pred) {
  llvm::SmallVector<const CXXMethodDecl *, 4> Worklist{MD};
  llvm::SmallPtrSet<const CXXMethodDecl *, 4> Visited{MD};
  while (!Worklist.empty())
    for (const CXXMethodDecl *O : Worklist.pop_back_val()->overridden_methods())
      if (Visited.insert(O).second) {
        if (Pred(O))
          return true;
        Worklist.push_back(O);
      }
  return false;
}

bool ssaf::isPointerLike(QualType T) {
  if (const auto *Ref = T->getAs<ReferenceType>())
    T = Ref->getPointeeType();
  return isDataPointerType(T);
}

bool ssaf::isDataPointerType(QualType T) {
  return T->isObjectPointerType() || T->isObjCObjectPointerType();
}

llvm::StringRef ssaf::getStdClassName(const CXXRecordDecl *RD) {
  if (!RD || !RD->isInStdNamespace() || !RD->getIdentifier())
    return "";
  return RD->getName();
}

bool ssaf::isStdSmartPointer(const CXXRecordDecl *RD) {
  return llvm::is_contained({"unique_ptr", "shared_ptr", "weak_ptr"},
                            getStdClassName(RD));
}

bool ssaf::anyFieldOrBaseType(const RecordDecl &RD,
                              llvm::function_ref<bool(QualType)> Pred) {
  if (llvm::any_of(RD.fields(),
                   [&](const FieldDecl *F) { return Pred(F->getType()); }))
    return true;
  const auto *CRD = dyn_cast<CXXRecordDecl>(&RD);
  return CRD && llvm::any_of(CRD->bases(), [&](const CXXBaseSpecifier &B) {
           return Pred(B.getType());
         });
}

bool ssaf::ownsWhatItPointsTo(const CXXRecordDecl *RD) {
  return lifetimes::isGslOwnerType(RD) || isStdSmartPointer(RD);
}

void ssaf::forEachTypeArgument(const ClassTemplateSpecializationDecl *Spec,
                               llvm::function_ref<void(QualType)> Fn) {
  for (const TemplateArgument &Arg : Spec->getTemplateArgs().asArray()) {
    if (Arg.getKind() == TemplateArgument::Type)
      Fn(Arg.getAsType());
    else if (Arg.getKind() == TemplateArgument::Pack)
      for (const TemplateArgument &P : Arg.pack_elements())
        if (P.getKind() == TemplateArgument::Type)
          Fn(P.getAsType());
  }
}

bool PointerHolders::holds(QualType T) {
  if (T.isNull() || T->isDependentType())
    return false;
  T = T.getCanonicalType();
  if (T->isReferenceType() || T->isObjectPointerType() ||
      T->isBlockPointerType())
    return true;
  if (T->isObjCObjectPointerType())
    return Counted == Objects::All ||
           (Counted == Objects::Unretained &&
            T.getObjCLifetime() == Qualifiers::OCL_ExplicitNone);
  while (const ArrayType *AT = T->getAsArrayTypeUnsafe())
    T = AT->getElementType().getCanonicalType();
  if (lifetimes::isGslPointerType(T))
    return true;
  const auto *RD = T->getAsRecordDecl();
  return RD && holds(cast<RecordDecl>(RD->getCanonicalDecl()));
}

bool PointerHolders::holdsBesidesObjects(QualType T) {
  if (Counted == Objects::None)
    return holds(T);
  if (!WithoutObjects)
    WithoutObjects.reset(new PointerHolders(Objects::None));
  return WithoutObjects->holds(T);
}

void PointerHolders::setOwnership(
    std::function<Ownership(const CXXRecordDecl *)> Classify) {
  Escaping.reset(new PointerHolders(Counted));
  Escaping->Classify = std::move(Classify);
}

bool PointerHolders::holdsEscaping(QualType T) {
  return Escaping ? Escaping->holds(T) : holds(T);
}

const CXXRecordDecl *PointerHolders::findOwner(QualType T) {
  if (!Escaping)
    return nullptr;
  llvm::SmallPtrSet<const RecordDecl *, 8> Seen;
  return findOwner(T, Seen);
}

const CXXRecordDecl *
PointerHolders::findOwner(QualType T,
                          llvm::SmallPtrSetImpl<const RecordDecl *> &Seen) {
  if (T.isNull() || T->isDependentType())
    return nullptr;
  T = T.getCanonicalType();
  while (const ArrayType *AT = T->getAsArrayTypeUnsafe())
    T = AT->getElementType().getCanonicalType();
  const auto *RD = dyn_cast_or_null<CXXRecordDecl>(T->getAsRecordDecl());
  if (!RD || !Seen.insert(RD->getCanonicalDecl()).second || !holds(T))
    return nullptr;
  if (Escaping->Classify(RD) != Ownership::None)
    return RD;
  if (lifetimes::isStdCallableWrapperType(RD))
    return nullptr;
  const CXXRecordDecl *Found = nullptr;
  if (ownsWhatItPointsTo(RD)) {
    if (const auto *Spec = dyn_cast<ClassTemplateSpecializationDecl>(RD))
      forEachTypeArgument(Spec, [&](QualType Arg) {
        if (!Found)
          Found = findOwner(Arg, Seen);
      });
    return Found;
  }
  if (const RecordDecl *Def = RD->getDefinition())
    anyFieldOrBaseType(*Def, [&](QualType FT) {
      return (Found = findOwner(FT, Seen)) != nullptr;
    });
  return Found;
}

bool PointerHolders::holds(const RecordDecl *RD) {
  if (auto It = Memo.find(RD); It != Memo.end())
    return It->second;
  // A class holding itself again does so through an owner; whatever else
  // it holds decides.
  if (!Visiting.insert(RD).second) {
    ++Cycles;
    return false;
  }
  unsigned CyclesBefore = Cycles;
  bool Holds = false;
  const auto *CRD = dyn_cast<CXXRecordDecl>(RD);
  const auto *Spec = dyn_cast_or_null<ClassTemplateSpecializationDecl>(CRD);
  Ownership Owned = CRD && Classify ? Classify(CRD) : Ownership::None;
  auto TypeArguments = [&](bool SkipFirst) {
    if (!Spec)
      return;
    forEachTypeArgument(Spec, [&](QualType Arg) {
      if (!SkipFirst)
        Holds = Holds || holds(Arg);
      SkipFirst = false;
    });
  };
  if (CRD && lifetimes::isStdCallableWrapperType(CRD)) {
    Holds = true;
  } else if (Owned == Ownership::SmartPointer) {
    TypeArguments(/*SkipFirst=*/true);
  } else if (Owned != Ownership::None) {
    // Its own pointer fields point to what it owns.
    if (const RecordDecl *Def = RD->getDefinition())
      Holds = anyFieldOrBaseType(*Def, [&](QualType T) {
        T = T.getCanonicalType();
        return !T->isObjectPointerType() && !T->isObjCObjectPointerType() &&
               !T->isBlockPointerType() && holds(T);
      });
    else
      Holds = true;
    if (Owned == Ownership::PointeesAndElements)
      TypeArguments(/*SkipFirst=*/false);
  } else if (CRD && ownsWhatItPointsTo(CRD)) {
    if (!Spec)
      Holds = true;
    else
      forEachTypeArgument(Spec,
                          [&](QualType Arg) { Holds = Holds || holds(Arg); });
  } else if (const RecordDecl *Def = RD->getDefinition()) {
    Holds = anyFieldOrBaseType(*Def, [&](QualType T) { return holds(T); });
  } else {
    Holds = true;
  }
  Visiting.erase(RD);
  // What reached a class still being looked at is not known yet.
  if (Holds || Cycles == CyclesBefore)
    Memo[RD] = Holds;
  return Holds;
}
