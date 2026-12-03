//===- UnsafetyScoreSafeBuffers.cpp ---------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "UnsafetyScoreSafeBuffers.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"
#include "clang/Analysis/Analyses/UnsafeBufferUsage.h"
#include "clang/Basic/DiagnosticSema.h"
#include "clang/Lex/Preprocessor.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/ErrorHandling.h"

using namespace clang;
using namespace ssaf;

namespace {

/// \returns whether \p E names a parameter of `main`, about which
/// -Wunsafe-buffer-usage has a warning of its own.
bool refersToMainParam(const Expr *E) {
  const auto *DRE = dyn_cast<DeclRefExpr>(E->IgnoreParenImpCasts());
  const auto *PVD = DRE ? dyn_cast<ParmVarDecl>(DRE->getDecl()) : nullptr;
  const auto *FD =
      PVD ? dyn_cast<FunctionDecl>(PVD->getDeclContext()) : nullptr;
  return FD && FD->isMain();
}

constexpr unsigned LibcCallDiagIDs[] = {
    diag::warn_unsafe_buffer_libc_call,
    diag::warn_unsafe_buffer_libc_call_numeric_conversion,
    diag::warn_unsafe_buffer_libc_call_string_manipulation,
    diag::warn_unsafe_buffer_libc_call_string_examination,
    diag::warn_unsafe_buffer_libc_call_memory,
    diag::warn_unsafe_buffer_libc_call_io,
    diag::warn_unsafe_buffer_libc_call_printf,
    diag::warn_unsafe_buffer_libc_call_scanf,
};

unsigned getLibcCallDiagID(UnsafeLibcFunctionFamily Family) {
  switch (Family) {
  case UnsafeLibcFunctionFamily::Other:
    return diag::warn_unsafe_buffer_libc_call;
  case UnsafeLibcFunctionFamily::NumericConversion:
    return diag::warn_unsafe_buffer_libc_call_numeric_conversion;
  case UnsafeLibcFunctionFamily::StringManipulation:
    return diag::warn_unsafe_buffer_libc_call_string_manipulation;
  case UnsafeLibcFunctionFamily::StringExamination:
    return diag::warn_unsafe_buffer_libc_call_string_examination;
  case UnsafeLibcFunctionFamily::Memory:
    return diag::warn_unsafe_buffer_libc_call_memory;
  case UnsafeLibcFunctionFamily::IO:
    return diag::warn_unsafe_buffer_libc_call_io;
  case UnsafeLibcFunctionFamily::Printf:
    return diag::warn_unsafe_buffer_libc_call_printf;
  case UnsafeLibcFunctionFamily::Scanf:
    return diag::warn_unsafe_buffer_libc_call_scanf;
  }
  llvm_unreachable("unknown UnsafeLibcFunctionFamily");
}

/// The bit of the `PrintfInfo` of handleUnsafeLibcCall that tells that the
/// callee has the format attribute (see UnsafeBufferUsageHandler).
constexpr unsigned FormatAttrBit = 0x8;

/// Records what the analysis reports, and whether the warning Sema would emit
/// about it, with the diagnostic and at the location Sema uses (see
/// UnsafeBufferUsageReporter in AnalysisBasedWarnings.cpp), is suppressed.
/// Everything is reported, whichever warnings are enabled and whatever the
/// opt-out regions are.
class SafeBuffersReporter final : public UnsafeBufferUsageHandler {
public:
  /// \p PP is null if Sema does not warn in the analyzed declaration.
  SafeBuffersReporter(ASTContext &Ctx, const Preprocessor *PP,
                      llvm::DenseMap<const Stmt *, SafeBuffersReport> &Reports)
      : Diags(Ctx.getDiagnostics()), SM(Ctx.getSourceManager()), PP(PP),
        Reports(Reports) {}

  void handleUnsafeOperation(const Stmt *Op, bool, ASTContext &) override {
    const Expr *Buffer = nullptr;
    if (const auto *ASE = dyn_cast<ArraySubscriptExpr>(Op))
      Buffer = ASE->getBase();
    else if (const auto *BO = dyn_cast<BinaryOperator>(Op))
      Buffer = BO->getRHS()->getType()->isIntegerType() ? BO->getLHS()
                                                        : BO->getRHS();
    else if (const auto *UO = dyn_cast<UnaryOperator>(Op))
      Buffer = UO->getSubExpr();
    if (Buffer) {
      report(Op,
             refersToMainParam(Buffer)
                 ? diag::warn_unsafe_buffer_operation_main_argv
                 : diag::warn_unsafe_buffer_operation,
             Buffer->getExprLoc(), /*Charged=*/true);
      return;
    }
    // A call to a function or constructor annotated
    // [[clang::unsafe_buffer_usage]].
    if (isa<CallExpr, CXXConstructExpr>(Op)) {
      report(Op, diag::warn_unsafe_buffer_operation, Op->getBeginLoc(),
             /*Charged=*/false);
      return;
    }
    // Accessing a field annotated [[clang::unsafe_buffer_usage]] has no
    // undefined behavior of its own; indexing its value is charged. Casting
    // the result of `data()` of a container to a pointer to a larger type is
    // charged a Cast obligation, and the accesses through it Bounds ones.
  }

  void handleUnsafeLibcCall(const CallExpr *Call, unsigned PrintfInfo,
                            UnsafeLibcFunctionFamily Family, ASTContext &,
                            const Expr *) override {
    report(Call,
           PrintfInfo & FormatAttrBit
               ? diag::warn_unsafe_buffer_format_attr_call
               : getLibcCallDiagID(Family),
           Call->getBeginLoc(), /*Charged=*/false);
  }

  void handleUnsafeOperationInContainer(const Stmt *Op, bool,
                                        ASTContext &) override {
    SourceLocation Loc = Op->getBeginLoc();
    if (const auto *Construct = dyn_cast<CXXConstructExpr>(Op))
      Loc = Construct->getLocation();
    else if (const auto *Call = dyn_cast<CallExpr>(Op))
      Loc = Call->getExprLoc();
    report(Op, diag::warn_unsafe_buffer_usage_in_container, Loc,
           /*Charged=*/false);
  }

  void handleUnsafeOperationInStringView(const Stmt *Op, bool,
                                         ASTContext &) override {
    SourceLocation Loc = Op->getBeginLoc();
    if (const auto *Construct = dyn_cast<CXXConstructExpr>(Op))
      Loc = Construct->getLocation();
    report(Op, diag::warn_unsafe_buffer_usage_in_container, Loc,
           /*Charged=*/false);
  }

  void handleUnsafeUniquePtrArrayAccess(const DynTypedNode &Node, bool,
                                        ASTContext &) override {
    if (const auto *S = Node.get<Stmt>())
      report(S, diag::warn_unsafe_buffer_usage_unique_ptr_array_access,
             S->getBeginLoc(), /*Charged=*/true);
  }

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
  // itself, depend on this, so only whether a warning is suppressed does.
  bool ignoreUnsafeBufferInStaticSizedArray(
      const SourceLocation &Loc) const override {
    return Diags.isIgnored(diag::warn_unsafe_buffer_usage_in_static_sized_array,
                           Loc);
  }
  std::string getUnsafeBufferUsageAttributeTextAt(SourceLocation,
                                                  StringRef) const override {
    return "";
  }

private:
  /// Records that Sema warns about \p S at \p Loc with \p DiagID.
  void report(const Stmt *S, unsigned DiagID, SourceLocation Loc,
              bool Charged) {
    // Sema emits the warning where it is enabled, unless the operation, at
    // its beginning, is in an opt-out region.
    bool Suppressed = PP && !Diags.isIgnored(DiagID, Loc) &&
                      PP->isSafeBufferOptOut(SM, S->getBeginLoc());
    auto [It, Inserted] =
        Reports.try_emplace(S, SafeBuffersReport{Charged, Suppressed});
    // A call to a libc function with the format attribute is reported with
    // two warnings, and a lambda in a block with the block and on its own.
    // It is charged here unless every report says it is charged elsewhere.
    if (!Inserted) {
      It->second.Charged &= Charged;
      It->second.Suppressed |= Suppressed;
    }
  }

  const DiagnosticsEngine &Diags;
  const SourceManager &SM;
  const Preprocessor *PP;
  llvm::DenseMap<const Stmt *, SafeBuffersReport> &Reports;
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

bool SafeBuffersModel::semaWarnsIn(const Decl *D) const {
  // Sema analyzes functions and blocks, and reaches default member
  // initializers only through the constructors that use them.
  if (!PP || !isa<FunctionDecl, BlockDecl>(D))
    return false;
  // Nor a function annotated [[clang::unsafe_buffer_usage]], whose callers
  // are warned about instead; the extractor exports its Bounds obligations
  // to them.
  if (D->hasAttr<UnsafeBufferUsageAttr>())
    return false;
  const DiagnosticsEngine &Diags = Ctx.getDiagnostics();
  // Sema's notion of a system header, not the score's (UnsafetyScoreSystem.h):
  // where Sema does not warn, nothing is suppressed.
  if (Diags.hasUncompilableErrorOccurred() || Diags.getIgnoreAllWarnings() ||
      (Diags.getSuppressSystemWarnings() &&
       Ctx.getSourceManager().isInSystemHeader(D->getLocation())))
    return false;
  // As shouldRunUnsafeBufferUsageAnalysis in AnalysisBasedWarnings.cpp.
  SourceLocation Loc = D->getBeginLoc();
  auto Enabled = [&](unsigned DiagID) { return !Diags.isIgnored(DiagID, Loc); };
  return Enabled(diag::warn_unsafe_buffer_operation) ||
         Enabled(diag::warn_unsafe_buffer_variable) ||
         Enabled(diag::warn_unsafe_buffer_usage_in_container) ||
         (Ctx.getLangOpts().CPlusPlus &&
          (llvm::any_of(LibcCallDiagIDs, Enabled) ||
           Enabled(diag::warn_unsafe_buffer_format_attr_call)));
}

/// \returns whether \p FD may be a function of the C library whose calls
/// -Wunsafe-buffer-usage reports: a function of the global or `std`
/// namespace taking a pointer, or variadic.
static bool mayBeUnsafeLibcFunction(const FunctionDecl *FD) {
  const DeclContext *DC = FD->getDeclContext()->getRedeclContext();
  if (!DC->isTranslationUnit() && !FD->isInStdNamespace())
    return false;
  return FD->isVariadic() ||
         llvm::any_of(FD->parameters(), [](const ParmVarDecl *P) {
           return P->getType()->isPointerType();
         });
}

void SafeBuffersModel::reportConservatively(const Decl *D) {
  // Calls and constructions in the body, not in the lambdas in it, which are
  // analyzed on their own.
  llvm::SmallVector<const Stmt *, 16> Worklist{D->getBody()};
  while (!Worklist.empty()) {
    const Stmt *S = Worklist.pop_back_val();
    if (!S)
      continue;
    if (const auto *L = dyn_cast<LambdaExpr>(S)) {
      llvm::append_range(Worklist, L->capture_inits());
      continue;
    }
    const FunctionDecl *Callee = nullptr;
    if (const auto *Call = dyn_cast<CallExpr>(S))
      Callee = Call->getDirectCallee();
    else if (const auto *Construct = dyn_cast<CXXConstructExpr>(S))
      Callee = Construct->getConstructor();
    if (Callee && (Callee->hasAttr<UnsafeBufferUsageAttr>() ||
                   (isa<CallExpr>(S) && mayBeUnsafeLibcFunction(Callee))))
      Reports.try_emplace(S, SafeBuffersReport{/*Charged=*/false,
                                               /*Suppressed=*/false});
    llvm::append_range(Worklist, S->children());
  }
}

void SafeBuffersModel::analyze(const Decl *D) {
  // The analysis skips a lambda in a function, whose body it analyzes with
  // the function instead. That body is the template of a generic lambda,
  // not its specializations, nor the lambdas in them, so the analysis never
  // sees those: what it may report there is charged conservatively.
  const Decl *Contributor = D;
  while (const auto *MD = dyn_cast<CXXMethodDecl>(D)) {
    if (!MD->getParent()->isLambda())
      break;
    const FunctionDecl *Enclosing = MD->getParent()->isLocalClass();
    if (!Enclosing)
      break;
    if (MD->isFunctionTemplateSpecialization()) {
      if (hasCode(Contributor) && Analyzed.insert(Contributor).second)
        reportConservatively(Contributor);
      return;
    }
    D = Enclosing;
  }
  if (D->isTemplated() || !hasCode(D) || !Analyzed.insert(D).second)
    return;
  SafeBuffersReporter Reporter(Ctx, semaWarnsIn(D) ? PP : nullptr, Reports);
  checkUnsafeBufferUsage(D, Reporter, /*EmitSuggestions=*/false);
}
