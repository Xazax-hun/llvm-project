//===- SSAFAnalysesCommon.h -------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
//  Common code in SSAF analyses implementations
//
//===----------------------------------------------------------------------===//
#ifndef LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_SSAFANALYSESCOMMON_H
#define LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_SSAFANALYSESCOMMON_H

#include "clang/AST/ASTContext.h"
#include "clang/AST/ASTTypeTraits.h"
#include "clang/AST/Decl.h"
#include "clang/Frontend/SSAFOptions.h"
#include "clang/ScalableStaticAnalysis/Core/Model/EntityId.h"
#include "clang/ScalableStaticAnalysis/Core/TUSummary/TUSummaryBuilder.h"
#include "clang/ScalableStaticAnalysis/Core/TUSummary/TUSummaryExtractor.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/raw_ostream.h"
#include <memory>
#include <optional>

namespace clang::ssaf {
class SSAFOptions;

///\return a short descriptions of a json::Value
std::string describeJSONValue(const llvm::json::Value &V);
///\return a short descriptions of a json::Array
std::string describeJSONValue(const llvm::json::Array &A);
///\return a short descriptions of a json::Object
std::string describeJSONValue(const llvm::json::Object &O);

template <typename NodeTy, typename... Ts>
llvm::Error makeErrAtNode(clang::ASTContext &Ctx, const NodeTy *N,
                          llvm::StringRef Fmt, const Ts &...Args) {
  std::string LocStr = N->getBeginLoc().printToString(Ctx.getSourceManager());
  return llvm::createStringError((Fmt + " at %s").str().c_str(), Args...,
                                 LocStr.c_str());
}

template <typename JSONTy, typename... Ts>
llvm::Error makeSawButExpectedError(const JSONTy &Saw, llvm::StringRef Expected,
                                    const Ts &...ExpectedArgs) {
  std::string Fmt = ("saw %s but expected " + Expected).str();
  std::string SawStr = describeJSONValue(Saw);

  return llvm::createStringError(Fmt.c_str(), SawStr.c_str(), ExpectedArgs...);
}

///\return true iff expression `E` has pointer or array type.
inline bool hasPtrOrArrType(const Expr *E) {
  return llvm::isa<clang::PointerType, clang::ArrayType>(
      E->getType().getCanonicalType());
}

///\return true iff Decl `D` has (reference-to) pointer or array type.
inline bool hasPtrOrArrType(const ValueDecl *D) {
  return llvm::isa<clang::PointerType, clang::ArrayType>(
      D->getType().getNonReferenceType().getCanonicalType());
}

llvm::Error makeEntityNameErr(clang::ASTContext &Ctx,
                              const clang::NamedDecl *D);

/// Log a warning from an llvm::Error
inline void logWarningFromError(llvm::Error Err) {
  DEBUG_WITH_TYPE("ssaf-analyses", llvm::errs() << Err);
  llvm::consumeError(std::move(Err));
}

/// Find all contributors in an AST. The found contributors are organized as a
/// map from the canonical declaration of each entity to all of its
/// declarations, in the order they are first seen in the AST, so summaries are
/// emitted deterministically.
///
/// \p Options controls which declarations qualify as contributors. By default
/// the visitor preserves the original SSAF behavior of skipping block-scope
/// (function-local) variable declarations; setting
/// \c Options.IncludeLocalEntities to \c true also collects local variables
/// (excluding function parameters, which are addressed via their parent
/// function's USR).
///
/// Unless \p ExtractFromSystemHeaders, the declarations of system headers are
/// skipped: those for which \p IsSystem returns true if given, otherwise
/// those clang considers in a system header.
void findContributors(
    ASTContext &Ctx, const SSAFOptions &Options,
    llvm::MapVector<const NamedDecl *, std::vector<const NamedDecl *>>
        &Contributors,
    bool ExtractFromSystemHeaders = true,
    llvm::function_ref<bool(const Decl *)> IsSystem = nullptr);

/// Perform "MatchAction" on each Stmt and Decl belonging to the `Contributor`.
/// \param Contributor
/// \param MatchActionRef a reference (view) to a "MatchAction"
void findMatchesIn(
    const NamedDecl *Contributor,
    llvm::function_ref<void(const DynTypedNode &)> MatchActionRef);

/// The standard contributor-summary extraction procedure:
///   1. Find and group all contributor decls by their canonical decls.
///   2. Use \p Extract to get an EntitySummary of a contributor from all of its
///   decls.
///   3. Insert the EntitySummary into the \p Builder.
///
/// \param ExtractorFnT the template parameter that should be a function type
/// 'std::unique_ptr<SummaryT>(std::vector<const NamedDecl *>)' for different
/// entity summary type `SummaryT`s
/// \param ExtractFn The function that extracts summaries of a contributor from
/// its decls.
/// \param ExtractorName The optional information inserted into the warning
/// message when duplicate contributor names (EntityNames) are seen.
/// \param ExtractFromSystemHeaders Whether contributors in system headers are
/// extracted, if not as the SSAFOptions say.
/// \param IsSystem What a system header is, if not what clang considers one
/// (see findContributors).
///
/// The UnsafetyScore extractor (UnsafetyScoreExtractor.cpp) has its own copy
/// of this loop, which moves what each accepted summary records for its
/// translation unit and drops summaries left with nothing before an entity
/// is created for them (a hook here would have to run after the duplicate
/// check, which needs the entity): keep the two in sync.
template <typename ExtractorFnT>
void extractAndAddSummaries(
    TUSummaryExtractor &Extractor, TUSummaryBuilder &Builder, ASTContext &Ctx,
    ExtractorFnT ExtractFn, llvm::StringRef ExtractorName = "",
    std::optional<bool> ExtractFromSystemHeaders = std::nullopt,
    llvm::function_ref<bool(const Decl *)> IsSystem = nullptr) {
  llvm::MapVector<const NamedDecl *, std::vector<const NamedDecl *>>
      Contributors;
  findContributors(Ctx, Extractor.getOptions(), Contributors,
                   ExtractFromSystemHeaders.value_or(
                       Extractor.getOptions().ExtractFromSystemHeaders),
                   IsSystem);
  for (const auto &[Cano, Decls] : Contributors) {
    assert(!Decls.empty() &&
           "'findContributors' guarantees that 'Decls' are non-empty");
    assert(!Decls[0]->isImplicit() &&
           "'findContributors' guarantees that 'Decls' are non-implicit");

    // Templates are skipped, but their instantiations are handled. The idea
    // is that we can conclude facts about a template through all of its
    // instantiations.
    if (Decls[0]->isTemplated())
      continue;

    auto Summary = ExtractFn(Decls);
    assert(Summary);
    if (Summary->empty())
      continue;

    if (auto Id = Extractor.addEntity(Decls[0])) {
      if (!Builder.addSummary(*Id, std::move(Summary)).second)
        logWarningFromError(makeErrAtNode(
            Ctx, Decls[0], "dropping duplicate %s summary for entity %s",
            ExtractorName.str().c_str(), Decls[0]->getNameAsString().c_str()));
    } else
      logWarningFromError(makeEntityNameErr(Ctx, Decls[0]));
  }
}

} // namespace clang::ssaf

#endif // LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_SSAFANALYSESCOMMON_H
