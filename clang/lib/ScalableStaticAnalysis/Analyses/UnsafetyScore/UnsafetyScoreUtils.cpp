//===- UnsafetyScoreUtils.cpp ---------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "UnsafetyScoreUtils.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"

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

const Expr *ssaf::ignoreParenNoOpCasts(const Expr *E) {
  while (true) {
    E = E->IgnoreParens();
    const auto *ICE = dyn_cast<ImplicitCastExpr>(E);
    if (!ICE || ICE->getCastKind() != CK_NoOp)
      return E;
    E = ICE->getSubExpr();
  }
}

const Expr *ssaf::ignoreTemporaries(const Expr *E) {
  while (true) {
    E = E->IgnoreParens();
    if (const auto *FE = dyn_cast<FullExpr>(E))
      E = FE->getSubExpr();
    else if (const auto *MTE = dyn_cast<MaterializeTemporaryExpr>(E))
      E = MTE->getSubExpr();
    else if (const auto *BTE = dyn_cast<CXXBindTemporaryExpr>(E))
      E = BTE->getSubExpr();
    else if (const auto *ICE = dyn_cast<ImplicitCastExpr>(E);
             ICE && (ICE->getCastKind() == CK_NoOp ||
                     ICE->getCastKind() == CK_ConstructorConversion))
      E = ICE->getSubExpr();
    else
      return E;
  }
}

const VarDecl *ssaf::getRootVariable(const Expr *E) {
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
    return DRE ? dyn_cast<VarDecl>(DRE->getDecl()) : nullptr;
  }
}

bool ssaf::isPointerLike(QualType T) {
  if (const auto *Ref = T->getAs<ReferenceType>())
    T = Ref->getPointeeType();
  return T->isObjectPointerType();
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
