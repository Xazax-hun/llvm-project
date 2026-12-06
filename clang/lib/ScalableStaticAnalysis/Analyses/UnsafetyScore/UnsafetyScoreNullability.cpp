//===- UnsafetyScoreNullability.cpp ---------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "UnsafetyScoreNullability.h"
#include "UnsafetyScoreUtils.h"
#include "clang/AST/Attr.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclObjC.h"
#include "clang/AST/Expr.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"

using namespace clang;
using namespace ssaf;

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

/// \returns whether the body \p Body may change the parameter \p P: it uses
/// it other than by reading its value (assigning it, `p += n`, `++p`,
/// taking its address, binding a reference to it, passing it by reference,
/// capturing it by reference).
static bool mayChange(const ParmVarDecl &P, const Stmt *Body) {
  llvm::SmallVector<std::pair<const Stmt *, const Stmt *>, 16> Worklist{
      {Body, nullptr}};
  while (!Worklist.empty()) {
    auto [S, Parent] = Worklist.pop_back_val();
    if (!S)
      continue;
    if (const auto *DRE = dyn_cast<DeclRefExpr>(S);
        DRE && DRE->getDecl() == &P) {
      const auto *Read = dyn_cast_or_null<ImplicitCastExpr>(Parent);
      if (!Read || Read->getCastKind() != CK_LValueToRValue)
        return true;
      continue;
    }
    // A parenthesized use is the use.
    const Stmt *ChildParent = isa<ParenExpr>(S) ? Parent : S;
    for (const Stmt *Child : S->children())
      Worklist.push_back({Child, ChildParent});
  }
  return false;
}

/// \returns whether \p D itself declares its parameter \p I non-null:
/// `_Nonnull` as written, or `nonnull` not inherited (Sema gives a
/// redeclaration what the previous one declares, which callers that only see
/// this one do not see).
static bool declaresNonNull(const FunctionDecl &D, unsigned I) {
  if (I >= D.getNumParams())
    return false;
  const ParmVarDecl *P = D.getParamDecl(I);
  const TypeSourceInfo *Written = P->getTypeSourceInfo();
  if (isNonNullPointer(Written ? Written->getType() : P->getType()))
    return true;
  if (const auto *A = P->getAttr<NonNullAttr>(); A && !A->isInherited())
    return true;
  return llvm::any_of(D.specific_attrs<NonNullAttr>(),
                      [&](const NonNullAttr *A) {
                        return !A->isInherited() && A->isNonNull(I);
                      });
}

/// \returns whether what the parameter \p P of \p FD, the definition, holds
/// is declared non-null wherever callers may see it, so that they are
/// charged for it: by every other declaration of \p FD in the translation
/// unit itself (the definition may have it from them) and, for a method, by
/// every method it overrides (a call through which passes what that
/// declares). A parameter only declared `nonnull` (its type is not
/// `_Nonnull`, so what is assigned to it is not charged) is not trusted if
/// the body may change it.
static bool isNonNullParameter(const ParmVarDecl &P, const FunctionDecl &FD) {
  unsigned I = P.getFunctionScopeIndex();
  if (!isNonNullPointer(P.getType()) && !hasNonNullAttribute(FD, I))
    return false;
  if (!llvm::all_of(FD.redecls(), [&](const FunctionDecl *R) {
        return R == &FD || declaresNonNull(*R, I);
      }))
    return false;
  if (const auto *MD = dyn_cast<CXXMethodDecl>(&FD)) {
    llvm::SmallVector<const CXXMethodDecl *, 4> Worklist(
        MD->overridden_methods());
    llvm::SmallPtrSet<const CXXMethodDecl *, 4> Visited;
    while (!Worklist.empty()) {
      const CXXMethodDecl *O = Worklist.pop_back_val();
      if (!Visited.insert(O).second)
        continue;
      if (!llvm::all_of(O->redecls(), [&](const FunctionDecl *R) {
            return declaresNonNull(*R, I);
          }))
        return false;
      llvm::append_range(Worklist, O->overridden_methods());
    }
  }
  return isNonNullPointer(P.getType()) || !mayChange(P, FD.getBody());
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
          FD && P->getType()->isObjectPointerType())
        return isNonNullParameter(*P, *FD);
    }
  if (isNonNullPointer(E->getType()))
    return true;
  const auto *Call = dyn_cast<CallExpr>(E);
  const FunctionDecl *FD = Call ? Call->getDirectCallee() : nullptr;
  return FD && E->getType()->isObjectPointerType() &&
         FD->hasAttr<ReturnsNonNullAttr>();
}

bool ssaf::requiresNonNullArgument(const FunctionDecl &FD, unsigned Index) {
  return llvm::any_of(FD.redecls(), [&](const FunctionDecl *R) {
    if (Index >= R->getNumParams())
      return false;
    QualType T = R->getParamDecl(Index)->getType();
    return T->isObjectPointerType() &&
           (isNonNullPointer(T) || hasNonNullAttribute(*R, Index));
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
