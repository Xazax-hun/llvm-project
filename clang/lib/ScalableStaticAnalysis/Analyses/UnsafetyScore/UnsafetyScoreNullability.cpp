//===- UnsafetyScoreNullability.cpp ---------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "UnsafetyScoreNullability.h"
#include "clang/AST/Attr.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclObjC.h"
#include "clang/AST/Expr.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"

using namespace clang;
using namespace ssaf;

const Expr *ssaf::ignoreParensAndFullExprs(const Expr *E) {
  while (true) {
    E = E->IgnoreParens();
    const auto *FE = dyn_cast<FullExpr>(E);
    if (!FE)
      return E;
    E = FE->getSubExpr();
  }
}

bool ssaf::isNonNullPointer(QualType T) {
  return !T.isNull() && T->isObjectPointerType() &&
         T->getNullability() == NullabilityKind::NonNull;
}

bool ssaf::hasNonNullAttribute(const FunctionDecl &FD, unsigned Index) {
  if (Index < FD.getNumParams() &&
      FD.getParamDecl(Index)->hasAttr<NonNullAttr>())
    return true;
  return llvm::any_of(
      FD.specific_attrs<NonNullAttr>(),
      [&](const NonNullAttr *A) { return A->isNonNull(Index); });
}

bool ssaf::isDeclaredNonNull(const Expr *E) {
  while (true) {
    E = ignoreParensAndFullExprs(E);
    if (const auto *ICE = dyn_cast<ImplicitCastExpr>(E)) {
      switch (ICE->getCastKind()) {
      case CK_LValueToRValue:
      case CK_NoOp:
      case CK_BitCast:
      case CK_DerivedToBase:
      case CK_UncheckedDerivedToBase:
        E = ICE->getSubExpr();
        continue;
      default:
        return false;
      }
    }
    if (const auto *CO = dyn_cast<ConditionalOperator>(E))
      return isDeclaredNonNull(CO->getTrueExpr()) &&
             isDeclaredNonNull(CO->getFalseExpr());
    if (const auto *BCO = dyn_cast<BinaryConditionalOperator>(E))
      return isDeclaredNonNull(BCO->getCommon()) &&
             isDeclaredNonNull(BCO->getFalseExpr());
    if (const auto *BO = dyn_cast<BinaryOperator>(E)) {
      // An assignment stores a value that is charged, and is the variable.
      switch (BO->getOpcode()) {
      case BO_Comma:
        E = BO->getRHS();
        continue;
      case BO_Assign:
      case BO_AddAssign:
      case BO_SubAssign:
        E = BO->getLHS();
        continue;
      case BO_Add:
      case BO_Sub:
        if (!E->getType()->isPointerType())
          return false;
        E = BO->getLHS()->getType()->isPointerType() ? BO->getLHS()
                                                     : BO->getRHS();
        continue;
      default:
        break;
      }
    }
    if (const auto *UO = dyn_cast<UnaryOperator>(E);
        UO && UO->isIncrementDecrementOp() && E->getType()->isPointerType()) {
      E = UO->getSubExpr();
      continue;
    }
    break;
  }
  if (const auto *DRE = dyn_cast<DeclRefExpr>(E))
    if (const auto *P = dyn_cast<ParmVarDecl>(DRE->getDecl())) {
      if (isa<ObjCMethodDecl>(P->getDeclContext()))
        return false;
      if (const auto *FD = dyn_cast<FunctionDecl>(P->getDeclContext());
          FD && P->getType()->isObjectPointerType() &&
          llvm::any_of(FD->redecls(), [&](const FunctionDecl *R) {
            return hasNonNullAttribute(*R, P->getFunctionScopeIndex());
          }))
        return true;
    }
  if (isNonNullPointer(E->getType()))
    return true;
  const auto *Call = dyn_cast<CallExpr>(E);
  const FunctionDecl *FD = Call ? Call->getDirectCallee() : nullptr;
  return FD && E->getType()->isObjectPointerType() &&
         FD->hasAttr<ReturnsNonNullAttr>();
}

/// \returns whether the declaration \p FD declares its parameter \p Index
/// non-null, by its type or an attribute.
static bool declaresNonNull(const FunctionDecl &FD, unsigned Index) {
  if (Index >= FD.getNumParams())
    return false;
  const ParmVarDecl *P = FD.getParamDecl(Index);
  if (!P->getType()->isObjectPointerType())
    return false;
  return isNonNullPointer(P->getType()) || hasNonNullAttribute(FD, Index);
}

bool ssaf::requiresNonNullArgument(const FunctionDecl &FD, unsigned Index) {
  return llvm::any_of(FD.redecls(), [&](const FunctionDecl *R) {
    return declaresNonNull(*R, Index);
  });
}

bool ssaf::requiresNonNullReturn(const FunctionDecl &FD) {
  if (!FD.getReturnType().getNonReferenceType()->isObjectPointerType())
    return false;
  auto Declares = [](const FunctionDecl &D) {
    return llvm::any_of(D.redecls(), [](const FunctionDecl *R) {
      return isNonNullPointer(R->getReturnType().getNonReferenceType()) ||
             R->hasAttr<ReturnsNonNullAttr>();
    });
  };
  const auto *MD = dyn_cast<CXXMethodDecl>(&FD);
  if (!MD)
    return Declares(FD);
  // A call through a method it overrides relies on what that declares.
  llvm::SmallVector<const CXXMethodDecl *, 4> Worklist{MD};
  llvm::SmallPtrSet<const CXXMethodDecl *, 4> Visited{MD};
  while (!Worklist.empty()) {
    const CXXMethodDecl *M = Worklist.pop_back_val();
    if (Declares(*M))
      return true;
    for (const CXXMethodDecl *O : M->overridden_methods())
      if (Visited.insert(O).second)
        Worklist.push_back(O);
  }
  return false;
}
