//=======- RawPtrRefCheckerRules.cpp -----------------------------*- C++ -*-==//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "clang/StaticAnalyzer/Checkers/WebKit/RawPtrRefCheckerRules.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/ExprObjC.h"
#include "clang/Basic/SourceManager.h"
#include "clang/StaticAnalyzer/Checkers/WebKit/ASTUtils.h"
#include "clang/StaticAnalyzer/Checkers/WebKit/PtrTypesSemantics.h"
#include "clang/StaticAnalyzer/Checkers/WebKit/RawPtrRefSafetyModel.h"

namespace clang {

bool isRefCountingOperation(const CXXMethodDecl *MD) {
  if (!MD)
    return false;
  auto name = safeGetName(MD);
  return name == "ref" || name == "deref" ||
         name == "incrementCheckedPtrCount" ||
         name == "decrementCheckedPtrCount";
}

static bool isMethodOnWTFContainerType(const FunctionDecl *Decl) {
  if (!isa<CXXMethodDecl>(Decl))
    return false;
  auto *ClassDecl = Decl->getParent();
  if (!ClassDecl || !isa<CXXRecordDecl>(ClassDecl))
    return false;

  auto *NsDecl = ClassDecl->getParent();
  if (!NsDecl || !isa<NamespaceDecl>(NsDecl))
    return false;

  auto MethodName = safeGetName(Decl);
  auto ClsNameStr = safeGetName(ClassDecl);
  StringRef ClsName = ClsNameStr; // FIXME: Make safeGetName return StringRef.
  auto NamespaceName = safeGetName(NsDecl);
  // FIXME: These should be implemented via attributes.
  return NamespaceName == "WTF" &&
         (MethodName == "find" || MethodName == "findIf" ||
          MethodName == "reverseFind" || MethodName == "reverseFindIf" ||
          MethodName == "findIgnoringASCIICase" || MethodName == "get" ||
          MethodName == "inlineGet" || MethodName == "contains" ||
          MethodName == "containsIf" ||
          MethodName == "containsIgnoringASCIICase" ||
          MethodName == "startsWith" || MethodName == "endsWith" ||
          MethodName == "startsWithIgnoringASCIICase" ||
          MethodName == "endsWithIgnoringASCIICase" ||
          MethodName == "substring") &&
         (ClsName.ends_with("Vector") || ClsName.ends_with("Set") ||
          ClsName.ends_with("Map") || ClsName == "StringImpl" ||
          ClsName.ends_with("String"));
}

bool shouldSkipCallArgs(const Expr *CE, unsigned NumArgs,
                        const FunctionDecl *Callee,
                        const PtrRefSafetyModel &Model,
                        const TrivialFunctionAnalysis &TFA,
                        const SourceManager &SM) {
  if (SM.isInSystemHeader(CE->getExprLoc()))
    return true;

  if (Callee && TFA.isTrivial(Callee))
    return true;

  if (isTrivialBuiltinFunction(Callee))
    return true;

  if (NumArgs == 0)
    return false;

  // If an assignment is problematic we should warn about the sole existence
  // of object on LHS.
  if (auto *MemberOp = dyn_cast<CXXOperatorCallExpr>(CE)) {
    // Note: assignemnt to built-in type isn't derived from CallExpr.
    if (MemberOp->getOperator() ==
        OO_Equal) { // Ignore assignment to Ref/RefPtr.
      auto *callee = MemberOp->getDirectCallee();
      if (auto *calleeDecl = dyn_cast<CXXMethodDecl>(callee)) {
        if (const CXXRecordDecl *classDecl = calleeDecl->getParent()) {
          if (Model.isSafePtr(classDecl))
            return true;
        }
      }
    }
    if (MemberOp->isAssignmentOp())
      return false;
  }

  if (!Callee)
    return false;

  if (isMethodOnWTFContainerType(Callee))
    return true;

  auto overloadedOperatorType = Callee->getOverloadedOperator();
  if (overloadedOperatorType == OO_EqualEqual ||
      overloadedOperatorType == OO_ExclaimEqual ||
      overloadedOperatorType == OO_LessEqual ||
      overloadedOperatorType == OO_GreaterEqual ||
      overloadedOperatorType == OO_Spaceship ||
      overloadedOperatorType == OO_AmpAmp ||
      overloadedOperatorType == OO_PipePipe)
    return true;

  if (isCtorOfSafePtr(Callee) || isPtrConversion(Callee))
    return true;

  auto name = safeGetName(Callee);
  if (name == "adoptRef" || name == "getPtr" || name == "WeakPtr" ||
      name == "is" || name == "equal" || name == "hash" || name == "isType" ||
      // FIXME: Most/all of these should be implemented via attributes.
      name == "CFEqual" || name == "equalIgnoringASCIICase" ||
      name == "equalIgnoringASCIICaseCommon" ||
      name == "equalIgnoringNullity" || name == "toString")
    return true;

  return false;
}

bool callArgsCheckerVisitsCall(const CallExpr *CE) {
  // Keep in sync with RawPtrRefCallArgsChecker::visitCallExpr.
  if (CE->getDirectCallee())
    return true;
  const Decl *D = CE->getCalleeDecl();
  const FunctionType *FnType = D ? D->getFunctionType() : nullptr;
  return isa_and_nonnull<FunctionProtoType>(FnType);
}

bool isCallArgOriginSafe(
    const Expr *Origin, bool IsSafe, bool PtrIsLifetimeBoundToOrigin,
    QualType SinkType, const PtrRefSafetyModel &Model,
    const EnsureFunctionAnalysis &EFA,
    llvm::function_ref<bool(const Expr *)> IsPtrOriginSafe) {
  if (IsSafe)
    return true;
  if (isNullPtr(Origin))
    return true;
  if (isa<IntegerLiteral>(Origin)) {
    // FIXME: Check the value.
    // foo(123)
    return true;
  }
  if (isa<CXXBoolLiteralExpr>(Origin))
    return true;
  if (isa<ObjCStringLiteral>(Origin))
    return true;
  if (!Model.checksForInteriorDestruction() && originOutlivesCall(Origin))
    return true;
  if (EFA.isACallToEnsureFn(Origin)) {
    auto *MCE = dyn_cast<CXXMemberCallExpr>(Origin);
    assert(MCE);
    if (IsPtrOriginSafe(MCE->getImplicitObjectArgument()))
      return true;
  }
  if (Model.isSafeExpr(Origin, PtrIsLifetimeBoundToOrigin, SinkType,
                       /*SinkMayEscape=*/false))
    return true;
  return false;
}

} // namespace clang
