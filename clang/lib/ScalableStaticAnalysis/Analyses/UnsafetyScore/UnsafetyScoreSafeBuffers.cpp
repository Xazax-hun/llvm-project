//===- UnsafetyScoreSafeBuffers.cpp ---------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "UnsafetyScoreSafeBuffers.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"
#include "clang/Analysis/Analyses/UnsafeBufferUsage.h"

using namespace clang;
using namespace ssaf;

namespace {

/// Records the operations the analysis reports that the extractor does not
/// charge itself. Everything is reported, whichever warnings are enabled and
/// whatever the opt-out regions are.
class SafeBuffersReporter final : public UnsafeBufferUsageHandler {
public:
  explicit SafeBuffersReporter(llvm::DenseSet<const Stmt *> &Reports)
      : Reports(Reports) {}

  void handleUnsafeOperation(const Stmt *Op, bool, ASTContext &) override {
    // A call to a function or constructor annotated
    // [[clang::unsafe_buffer_usage]]. Raw pointer arithmetic and subscripts
    // are charged by the extractor. Accessing a field annotated
    // [[clang::unsafe_buffer_usage]] has no undefined behavior of its own;
    // indexing its value is charged. Casting the result of `data()` of a
    // container to a pointer to a larger type is charged a Cast obligation,
    // and the accesses through it Bounds ones.
    if (isa<CallExpr, CXXConstructExpr>(Op))
      Reports.insert(Op);
  }

  void handleUnsafeLibcCall(const CallExpr *Call, unsigned,
                            UnsafeLibcFunctionFamily, ASTContext &,
                            const Expr *) override {
    Reports.insert(Call);
  }

  void handleUnsafeOperationInContainer(const Stmt *Op, bool,
                                        ASTContext &) override {
    Reports.insert(Op);
  }

  void handleUnsafeOperationInStringView(const Stmt *Op, bool,
                                         ASTContext &) override {
    Reports.insert(Op);
  }

  // Subscripts of `std::unique_ptr<T[]>` are charged by the extractor.
  void handleUnsafeUniquePtrArrayAccess(const DynTypedNode &, bool,
                                        ASTContext &) override {}

  // Only reported with suggestions, which are not requested.
  void handleUnsafeVariableGroup(const VarDecl *, const VariableGroupsManager &,
                                 FixItList &&, const Decl *,
                                 const FixitStrategy &) override {}

  bool isSafeBufferOptOut(const SourceLocation &) const override {
    return false;
  }
  bool ignoreUnsafeBufferInContainer(const SourceLocation &) const override {
    return false;
  }
  bool ignoreUnsafeBufferInLibcCall(const SourceLocation &) const override {
    return false;
  }
  bool
  ignoreUnsafeBufferInFormatAttrCall(const SourceLocation &) const override {
    return false;
  }
  // Only raw pointer subscripts and arithmetic, which the extractor charges
  // itself, depend on this.
  bool
  ignoreUnsafeBufferInStaticSizedArray(const SourceLocation &) const override {
    return false;
  }
  std::string getUnsafeBufferUsageAttributeTextAt(SourceLocation,
                                                  StringRef) const override {
    return "";
  }

private:
  llvm::DenseSet<const Stmt *> &Reports;
};

/// \returns whether \p D has code the analysis looks at.
bool hasCode(const Decl *D) {
  if (const auto *FD = dyn_cast<FunctionDecl>(D))
    return FD->doesThisDeclarationHaveABody() && FD->getBody();
  if (const auto *BD = dyn_cast<BlockDecl>(D))
    return BD->getBody();
  if (const auto *VD = dyn_cast<VarDecl>(D))
    return VD->getInit();
  if (const auto *FD = dyn_cast<FieldDecl>(D))
    return FD->getInClassInitializer();
  return false;
}

} // namespace

void SafeBuffersModel::analyze(const Decl *D) {
  // The analysis skips a lambda in a function, whose body it analyzes with
  // the function instead (only the template of a generic lambda, not its
  // specializations).
  while (const auto *MD = dyn_cast<CXXMethodDecl>(D)) {
    if (!MD->getParent()->isLambda())
      break;
    const FunctionDecl *Enclosing = MD->getParent()->isLocalClass();
    if (!Enclosing)
      break;
    D = Enclosing;
  }
  if (D->isTemplated() || !hasCode(D) || !Analyzed.insert(D).second)
    return;
  SafeBuffersReporter Reporter(Reports);
  checkUnsafeBufferUsage(D, Reporter, /*EmitSuggestions=*/false);
}
