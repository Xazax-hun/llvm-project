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
#include "clang/AST/DeclObjC.h"
#include "clang/AST/DynamicRecursiveASTVisitor.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/ExprObjC.h"
#include "clang/AST/ParentMapContext.h"
#include "clang/AST/StmtObjC.h"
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

bool isMethodOnWTFContainerType(const FunctionDecl *Decl) {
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

CallArgOriginKind
classifyCallArgOrigin(const Expr *Origin, bool IsSafe,
                      bool PtrIsLifetimeBoundToOrigin, QualType SinkType,
                      const PtrRefSafetyModel &Model,
                      const EnsureFunctionAnalysis &EFA,
                      llvm::function_ref<bool(const Expr *)> IsPtrOriginSafe) {
  if (IsSafe)
    return CallArgOriginKind::SafePtr;
  if (isNullPtr(Origin))
    return CallArgOriginKind::NullPtr;
  if (isa<IntegerLiteral>(Origin)) {
    // FIXME: Check the value.
    // foo(123)
    return CallArgOriginKind::Literal;
  }
  if (isa<CXXBoolLiteralExpr>(Origin))
    return CallArgOriginKind::Literal;
  if (isa<ObjCStringLiteral>(Origin))
    return CallArgOriginKind::Literal;
  if (!Model.checksForInteriorDestruction() && originOutlivesCall(Origin))
    return CallArgOriginKind::OutlivesCall;
  if (EFA.isACallToEnsureFn(Origin)) {
    auto *MCE = dyn_cast<CXXMemberCallExpr>(Origin);
    assert(MCE);
    if (IsPtrOriginSafe(MCE->getImplicitObjectArgument()))
      return CallArgOriginKind::EnsureFunction;
  }
  if (Model.isSafeExpr(Origin, PtrIsLifetimeBoundToOrigin, SinkType,
                       /*SinkMayEscape=*/false))
    return CallArgOriginKind::SafeExpr;
  return CallArgOriginKind::Unsafe;
}

namespace {

// FIXME: should be defined by anotations in the future
bool isRefcountedStringsHack(const VarDecl *V) {
  assert(V);
  auto safeClass = [](const std::string &className) {
    return className == "String" || className == "AtomString" ||
           className == "UniquedString" || className == "Identifier";
  };
  QualType QT = V->getType();
  auto *T = QT.getTypePtr();
  if (auto *CXXRD = T->getAsCXXRecordDecl()) {
    if (safeClass(safeGetName(CXXRD)))
      return true;
  }
  if (T->isPointerType() || T->isReferenceType()) {
    if (auto *CXXRD = T->getPointeeCXXRecordDecl()) {
      if (safeClass(safeGetName(CXXRD)))
        return true;
    }
  }
  return false;
}

struct GuardianVisitor : DynamicRecursiveASTVisitor {
  const VarDecl *Guardian{nullptr};
  bool GuardianIsRawPtrOrRef{false};

  explicit GuardianVisitor(const VarDecl *Guardian,
                           bool GuardianIsRawPtrOrRef = false)
      : Guardian(Guardian), GuardianIsRawPtrOrRef(GuardianIsRawPtrOrRef) {
    assert(Guardian);
  }

  bool VisitBinaryOperator(BinaryOperator *BO) override {
    if (BO->isAssignmentOp()) {
      if (auto *VarRef = dyn_cast<DeclRefExpr>(BO->getLHS())) {
        if (VarRef->getDecl() == Guardian)
          return false;
      }
    }
    return true;
  }

  bool VisitCXXConstructExpr(CXXConstructExpr *CE) override {
    auto *Ctor = CE->getConstructor();
    if (!Ctor)
      return false;
    unsigned ArgIndex = 0;
    for (auto *Arg : CE->arguments()) {
      QualType ParamType;
      if (ArgIndex < Ctor->getNumParams())
        ParamType = Ctor->getParamDecl(ArgIndex)->getType();
      if (mutatesGuardian(Arg, ParamType))
        return false;
      ArgIndex++;
    }
    return true;
  }

  bool VisitCallExpr(CallExpr *CE) override {
    auto *Callee = CE->getDirectCallee();
    if (!Callee)
      return !indirectCallMutatesGuardian(CE);
    if (isPtrConversion(Callee))
      return true;
    if (auto *Method = dyn_cast<CXXMethodDecl>(Callee)) {
      if (isGetterOfSafePtr(Method).value_or(false))
        return true;
    }
    // For a member operator call, the first argument is the implicit object.
    auto *OperatorMethod = dyn_cast<CXXMethodDecl>(Callee);
    if (!isa<CXXOperatorCallExpr>(CE) || !OperatorMethod ||
        !OperatorMethod->isImplicitObjectMemberFunction())
      OperatorMethod = nullptr;
    unsigned ArgIndex = 0;
    unsigned ArgOffset = OperatorMethod ? 1 : 0;
    for (auto *Arg : CE->arguments()) {
      QualType ParamType;
      if (ArgIndex >= ArgOffset) {
        unsigned ParmIndex = ArgIndex - ArgOffset;
        if (ParmIndex < Callee->getNumParams())
          ParamType = Callee->getParamDecl(ParmIndex)->getType();
      } else if (OperatorMethod->isConst()) {
        ArgIndex++;
        continue;
      }
      if (mutatesGuardian(Arg, ParamType))
        return false;
      ArgIndex++;
    }
    return true;
  }

  bool VisitCXXMemberCallExpr(CXXMemberCallExpr *MCE) override {
    if (GuardianIsRawPtrOrRef)
      return true;
    auto *Method = MCE->getMethodDecl();
    auto ObjType = MCE->getObjectType();
    if (ObjType.isConstQualified())
      return true;
    // A call through a pointer to member function has no method declaration.
    if (!Method) {
      if (auto *Prototype = getCalleePrototype(MCE);
          Prototype && Prototype->getMethodQuals().hasConst())
        return true;
    }
    auto *ThisArg = MCE->getImplicitObjectArgument()->IgnoreParenCasts();
    if (auto *UO = dyn_cast<UnaryOperator>(ThisArg);
        UO && UO->getOpcode() == UO_AddrOf)
      ThisArg = UO->getSubExpr()->IgnoreParenCasts();
    if (auto *VarRef = dyn_cast<DeclRefExpr>(ThisArg)) {
      if (!isa_and_nonnull<CXXConversionDecl>(Method) &&
          VarRef->getDecl() == Guardian)
        return false;
    }
    return true;
  }

private:
  // Returns the prototype of the callee of a call through a function pointer,
  // a block, or a pointer to member function.
  static const FunctionProtoType *getCalleePrototype(const CallExpr *CE) {
    auto *CalleeExpr = CE->getCallee();
    if (!CalleeExpr)
      return nullptr;
    CalleeExpr = CalleeExpr->IgnoreParens();
    QualType CalleeType = CalleeExpr->getType();
    if (auto *BO = dyn_cast<BinaryOperator>(CalleeExpr); BO && BO->isPtrMemOp())
      CalleeType = BO->getRHS()->getType();
    if (QualType PointeeType = CalleeType->getPointeeType();
        !PointeeType.isNull())
      CalleeType = PointeeType;
    return CalleeType->getAs<FunctionProtoType>();
  }

  // A call through a function pointer, a block, or a pointer to member function
  // can only mutate the guardian if the guardian is passed to it, or if the
  // guardian is a __block variable that a block could have captured by
  // reference.
  bool indirectCallMutatesGuardian(const CallExpr *CE) {
    if (Guardian->hasAttr<BlocksAttr>())
      return true;
    auto *Prototype = getCalleePrototype(CE);
    unsigned ArgIndex = 0;
    for (auto *Arg : CE->arguments()) {
      QualType ParamType;
      if (Prototype && ArgIndex < Prototype->getNumParams())
        ParamType = Prototype->getParamType(ArgIndex);
      if (mutatesGuardian(Arg, ParamType))
        return true;
      ArgIndex++;
    }
    return false;
  }

  bool mutatesGuardian(const Expr *Arg, QualType ParamType) {
    Arg = Arg->IgnoreParenCasts();
    auto ArgType = !ParamType.isNull() ? ParamType : Arg->getType();
    bool IsAddressOf = false;
    if (auto *UO = dyn_cast<UnaryOperator>(Arg);
        UO && UO->getOpcode() == UO_AddrOf) {
      Arg = UO->getSubExpr()->IgnoreParenCasts();
      IsAddressOf = true;
    }
    auto *VarRef = dyn_cast<DeclRefExpr>(Arg);
    if (!VarRef || VarRef->getDecl() != Guardian)
      return false;
    if (GuardianIsRawPtrOrRef && !Guardian->getType()->isAnyPointerType())
      return false;
    if (IsAddressOf) {
      if (!ArgType->isPointerType())
        return false;
      return !ArgType->getPointeeType().isConstQualified();
    }
    if (GuardianIsRawPtrOrRef) {
      if (!ArgType->isReferenceType())
        return false;
      return !ArgType.getNonReferenceType().isConstQualified();
    }
    return !ArgType.getNonReferenceType().isConstQualified();
  }
};

bool isGuardedScopeEmbeddedInGuardianScope(const VarDecl *Guarded,
                                           const VarDecl *MaybeGuardian) {
  assert(Guarded);
  assert(MaybeGuardian);

  if (!MaybeGuardian->isLocalVarDecl())
    return false;

  const CompoundStmt *guardiansClosestCompStmtAncestor = nullptr;

  ASTContext &ctx = MaybeGuardian->getASTContext();

  for (DynTypedNodeList guardianAncestors = ctx.getParents(*MaybeGuardian);
       !guardianAncestors.empty();
       guardianAncestors = ctx.getParents(
           *guardianAncestors
                .begin()) // FIXME - should we handle all of the parents?
  ) {
    for (auto &guardianAncestor : guardianAncestors) {
      if (auto *CStmtParentAncestor = guardianAncestor.get<CompoundStmt>()) {
        guardiansClosestCompStmtAncestor = CStmtParentAncestor;
        break;
      }
    }
    if (guardiansClosestCompStmtAncestor)
      break;
  }

  if (!guardiansClosestCompStmtAncestor)
    return false;

  // We need to skip the first CompoundStmt to avoid situation when guardian is
  // defined in the same scope as guarded variable.
  const CompoundStmt *FirstCompondStmt = nullptr;
  for (DynTypedNodeList guardedVarAncestors = ctx.getParents(*Guarded);
       !guardedVarAncestors.empty();
       guardedVarAncestors = ctx.getParents(
           *guardedVarAncestors
                .begin()) // FIXME - should we handle all of the parents?
  ) {
    for (auto &guardedVarAncestor : guardedVarAncestors) {
      if (auto *CStmtAncestor = guardedVarAncestor.get<CompoundStmt>()) {
        if (!FirstCompondStmt) {
          FirstCompondStmt = CStmtAncestor;
          continue;
        }
        if (CStmtAncestor == guardiansClosestCompStmtAncestor) {
          GuardianVisitor guardianVisitor(MaybeGuardian);
          auto *GuardedScope = const_cast<CompoundStmt *>(FirstCompondStmt);
          return guardianVisitor.TraverseCompoundStmt(GuardedScope);
        }
      }
    }
  }

  return false;
}

} // namespace

// Returns the fast enumeration statement whose element is declared as V as in
// "for (T *V in Collection)".
const ObjCForCollectionStmt *
findObjCForCollectionStmtOfElement(const VarDecl *V) {
  ASTContext &Ctx = V->getASTContext();
  for (auto &VarParent : Ctx.getParents(*V)) {
    auto *DS = VarParent.get<DeclStmt>();
    if (!DS || !DS->isSingleDecl())
      continue;
    for (auto &DeclStmtParent : Ctx.getParents(*DS)) {
      auto *FCS = DeclStmtParent.get<ObjCForCollectionStmt>();
      if (FCS && FCS->getElement() == DS)
        return FCS;
    }
  }
  return nullptr;
}

Guardian findGuardian(const VarDecl *V, const Expr *InitArgOrigin,
                      const Decl *DeclWithIssue,
                      const PtrRefSafetyModel &Model) {
  auto *Ref = dyn_cast<DeclRefExpr>(InitArgOrigin);
  if (!Ref)
    return {};

  auto *MaybeGuardian = dyn_cast_or_null<VarDecl>(Ref->getFoundDecl());
  if (!MaybeGuardian)
    return {};

  auto Found = [&](GuardianKind Kind, bool Holds) {
    return Holds ? Guardian{Kind, MaybeGuardian} : Guardian{};
  };

  QualType GuardianType = MaybeGuardian->getType();
  // The collection of a fast enumeration is evaluated before the loop body is
  // entered and keeps its elements alive. A raw pointer local variable or
  // parameter holding the collection is checked on its own, so it only needs
  // to be left untouched by the loop body.
  if (auto *FCS = findObjCForCollectionStmtOfElement(V);
      FCS && !GuardianType.isNull() && GuardianType->isAnyPointerType() &&
      (MaybeGuardian->isLocalVarDecl() || isa<ParmVarDecl>(MaybeGuardian))) {
    GuardianVisitor Visitor(MaybeGuardian, /*GuardianIsRawPtrOrRef=*/true);
    return Found(GuardianKind::FastEnumerationCollection,
                 Visitor.TraverseStmt(const_cast<Stmt *>(FCS->getBody())));
  }

  if (!GuardianType.isNull()) {
    if (auto *Record = GuardianType->getAsCXXRecordDecl()) {
      bool IsSafePtr = Model.isSafePtr(Record);
      if (MaybeGuardian->isLocalVarDecl() &&
          (IsSafePtr || isRefcountedStringsHack(MaybeGuardian))) {
        // The collection of a fast enumeration is evaluated before the loop
        // body is entered so the guardian only needs to outlive the body.
        if (auto *FCS = findObjCForCollectionStmtOfElement(V)) {
          GuardianVisitor Visitor(MaybeGuardian);
          return Found(
              GuardianKind::FastEnumerationOwner,
              Visitor.TraverseStmt(const_cast<Stmt *>(FCS->getBody())));
        }
        if (isGuardedScopeEmbeddedInGuardianScope(V, MaybeGuardian))
          return Found(IsSafePtr ? GuardianKind::EnclosingScopeSmartPtr
                                 : GuardianKind::EnclosingScopeString,
                       true);
      }
    }
  }

  if (isa<ParmVarDecl>(MaybeGuardian)) {
    bool IsRawPtrOrRef =
        isUnsafePtrForStorage(Model, GuardianType).value_or(false);
    GuardianVisitor Visitor{MaybeGuardian, IsRawPtrOrRef};
    if (auto *FD = dyn_cast<FunctionDecl>(DeclWithIssue))
      return Found(GuardianKind::Parameter,
                   Visitor.TraverseStmt(FD->getBody()));
    if (auto *MD = dyn_cast<ObjCMethodDecl>(DeclWithIssue))
      return Found(GuardianKind::Parameter,
                   Visitor.TraverseStmt(MD->getBody()));
  }

  return {};
}

LocalVarOriginKind
classifyLocalVarOrigin(const VarDecl *V, const Expr *Origin, bool IsSafe,
                       bool OriginDependsOnFullExpressionTemporary,
                       bool PtrIsLifetimeBoundToOrigin, QualType SinkType,
                       const Decl *DeclWithIssue,
                       const PtrRefSafetyModel &Model,
                       const EnsureFunctionAnalysis &EFA, Guardian *G) {
  if (!Origin)
    return LocalVarOriginKind::NoOrigin;

  if (IsSafe)
    return OriginDependsOnFullExpressionTemporary ? LocalVarOriginKind::Unsafe
                                                  : LocalVarOriginKind::SafePtr;

  if (isa<CXXThisExpr>(Origin))
    return LocalVarOriginKind::This;

  if (isNullPtr(Origin))
    return LocalVarOriginKind::NullPtr;

  if (isa<IntegerLiteral>(Origin))
    return LocalVarOriginKind::IntegerLiteral;

  if (isConstOwnerPtrMemberExpr(Origin))
    return LocalVarOriginKind::ConstOwnerMember;

  if (EFA.isACallToEnsureFn(Origin))
    return LocalVarOriginKind::EnsureFunction;

  if (Model.isSafeExpr(Origin, PtrIsLifetimeBoundToOrigin, SinkType,
                       /*SinkMayEscape=*/false))
    return LocalVarOriginKind::SafeExpr;

  if (!Model.checksForInteriorDestruction()) {
    Guardian Found = findGuardian(V, Origin, DeclWithIssue, Model);
    if (Found.Kind != GuardianKind::None) {
      if (G)
        *G = Found;
      return LocalVarOriginKind::Guarded;
    }
  }

  return LocalVarOriginKind::Unsafe;
}

} // namespace clang
