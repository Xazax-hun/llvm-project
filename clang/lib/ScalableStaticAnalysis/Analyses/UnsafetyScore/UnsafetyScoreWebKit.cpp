//===- UnsafetyScoreWebKit.cpp --------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Reuses the rules of the WebKit checkers (clangStaticAnalyzerWebKitSupport)
// to tell whether they would accept a pointer.
//
//===----------------------------------------------------------------------===//

#include "UnsafetyScoreWebKit.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/ExprCXX.h"
#include "clang/Basic/SourceManager.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "clang/StaticAnalyzer/Checkers/WebKit/ASTUtils.h"
#include "clang/StaticAnalyzer/Checkers/WebKit/PtrTypesSemantics.h"
#include "clang/StaticAnalyzer/Checkers/WebKit/RawPtrRefCheckerRules.h"
#include "clang/StaticAnalyzer/Checkers/WebKit/RawPtrRefSafetyModel.h"
#include "llvm/ADT/SmallVector.h"

using namespace clang;
using namespace ssaf;

namespace {

/// One policy of RawPtrRefSafetyModel and the mechanism standing for its
/// checkers.
struct Family {
  Mechanism By;
  std::unique_ptr<PtrRefSafetyModel> Model;
};

} // namespace

class SaferCppModel::Impl {
public:
  explicit Impl(ASTContext &Ctx) : SM(Ctx.getSourceManager()), Ctx(Ctx) {
    Families.push_back({Mechanism::WebKitRefCounted, makeRefPtrSafetyModel()});
    Families.push_back({Mechanism::WebKitChecked, makeCheckedPtrSafetyModel()});
  }

  void decide(const FunctionDecl &FD, const Dereference &D, Obligation &O) {
    // `p[i]` accesses another object than the one `p` points to, which is
    // all the checkers vouch for.
    if (isa<ArraySubscriptExpr>(D.Site))
      return;
    llvm::SmallVector<const Family *, 2> Applicable;
    for (const Family &F : Families)
      if (F.Model->isUnsafePtr(D.Pointer->getType()).value_or(false))
        Applicable.push_back(&F);
    if (Applicable.empty() || !visitedByCheckers(FD))
      return;
    FileID File = fileOf(D.Site->getBeginLoc());
    const auto *MemberCall = dyn_cast_or_null<CXXMemberCallExpr>(D.Call);
    for (const Family *F : Applicable) {
      if (QualType ThisType;
          MemberCall && callArgsChecksThis(MemberCall, *F, ThisType)) {
        // The checker reports the object of the call unless it accepts it,
        // there, in the file of the obligation.
        if (fileOf(MemberCall->getImplicitObjectArgument()->getBeginLoc()) ==
            File)
          O.addConditional(F->By);
      } else if (accepts(D.Pointer, D.Pointer->getType(), *F)) {
        O.addConditional(F->By);
      }
    }
  }

  void decideArgument(const FunctionDecl &FD, const Expr *Call, const Expr *Arg,
                      QualType ParamType, CallArgument &A) {
    // The checker checks the default argument where it is written, in the
    // declaration of the callee.
    if (isa<CXXDefaultArgExpr>(Arg))
      return;
    llvm::SmallVector<const Family *, 2> Applicable;
    for (const Family &F : Families)
      if (F.Model->isUnsafePtr(ParamType).value_or(false))
        Applicable.push_back(&F);
    if (Applicable.empty() || !visitedByCheckers(FD))
      return;
    const FunctionDecl *Callee = nullptr;
    if (const auto *CE = dyn_cast<CallExpr>(Call)) {
      // The checker does not look at some indirect calls at all.
      if (!callArgsCheckerVisitsCall(CE))
        return;
      Callee = CE->getDirectCallee();
    } else {
      Callee = cast<CXXConstructExpr>(Call)->getConstructor();
    }
    // The checker reports the argument unless it accepts it, there, in the
    // file of the call.
    if (fileOf(Arg->getBeginLoc()) != fileOf(Call->getExprLoc()))
      return;
    for (const Family *F : Applicable)
      if (!shouldSkipCallArgs(Call, argumentsOf(Call).size(), Callee, *F->Model,
                              TFA, SM))
        A.addConditional(F->By);
  }

private:
  static llvm::ArrayRef<const Expr *> argumentsOf(const Expr *Call) {
    if (const auto *CE = dyn_cast<CallExpr>(Call))
      return {CE->getArgs(), CE->getNumArgs()};
    const auto *Construct = cast<CXXConstructExpr>(Call);
    return {Construct->getArgs(), Construct->getNumArgs()};
  }

  FileID fileOf(SourceLocation L) const {
    return SM.getFileID(SM.getExpansionLoc(L));
  }

  /// \returns whether the WebKit checkers visit the body of \p FD. They
  /// skip template patterns (checking instantiations instead) and the
  /// classes implementing smart pointers.
  bool visitedByCheckers(const FunctionDecl &FD) const {
    if (FD.isTemplated())
      return false;
    for (const DeclContext *DC = FD.getDeclContext(); DC; DC = DC->getParent())
      if (const auto *RD = dyn_cast<CXXRecordDecl>(DC);
          RD && isSmartPtrClass(safeGetName(RD)))
        return false;
    return true;
  }

  /// \returns whether RawPtrRefCallArgsChecker checks the object of \p Call
  /// for \p F, setting \p ThisType to the type it checks it as.
  bool callArgsChecksThis(const CXXMemberCallExpr *Call, const Family &F,
                          QualType &ThisType) {
    if (!callArgsCheckerVisitsCall(Call) ||
        isRefCountingOperation(Call->getMethodDecl()) ||
        shouldSkipCallArgs(Call, Call->getNumArgs(), Call->getDirectCallee(),
                           *F.Model, TFA, SM))
      return false;
    // The checker synthesizes `T &` for the implicit object parameter.
    ThisType =
        Ctx.getLValueReferenceType(Call->getObjectType().getCanonicalType());
    return F.Model->isUnsafePtr(ThisType).value_or(false);
  }

  /// \returns whether every origin of \p E is one RawPtrRefCallArgsChecker
  /// accepts for an argument for a parameter of type \p SinkType.
  bool accepts(const Expr *E, QualType SinkType, const Family &F) {
    const PtrRefSafetyModel &M = *F.Model;
    return tryToFindPtrOrigin(
        E, /*StopAtFirstRefCountedObj=*/true, M.checksForInteriorDestruction(),
        [&](const CXXRecordDecl *R) { return M.isSafePtr(R); },
        [&](QualType Ty) { return M.isSafePtrType(Ty); },
        [&](const Decl *D) { return M.isSafeDecl(D, SM); },
        [&](const Expr *Origin, bool IsSafe, bool /*FullExpressionTemporary*/,
            bool LifetimeBound) {
          return classifyCallArgOrigin(Origin, IsSafe, LifetimeBound, SinkType,
                                       M, EFA, [&](const Expr *Object) {
                                         return accepts(Object, QualType(), F);
                                       }) != CallArgOriginKind::Unsafe;
        });
  }

  const SourceManager &SM;
  ASTContext &Ctx;
  llvm::SmallVector<Family, 2> Families;
  TrivialFunctionAnalysis TFA;
  EnsureFunctionAnalysis EFA;
};

SaferCppModel::SaferCppModel(ASTContext &Ctx)
    : I(std::make_unique<Impl>(Ctx)) {}

SaferCppModel::~SaferCppModel() = default;

void SaferCppModel::decide(const FunctionDecl &FD, const Dereference &D,
                           Obligation &O) {
  I->decide(FD, D, O);
}

void SaferCppModel::decideArgument(const FunctionDecl &FD, const Expr *Call,
                                   const Expr *Arg, QualType ParamType,
                                   CallArgument &A) {
  I->decideArgument(FD, Call, Arg, ParamType, A);
}
