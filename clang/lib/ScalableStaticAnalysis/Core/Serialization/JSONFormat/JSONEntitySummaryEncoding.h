//===- JSONEntitySummaryEncoding.h ------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Opaque JSON-based entity summary encoding used by JSONFormat. Stores raw
// EntitySummary JSON blobs as compact JSON text and patches embedded entity ID
// references without requiring knowledge of the analysis schema. Text, not a
// JSON value tree, because a linker keeps every summary of a link unit, and a
// tree takes many times the memory of its text.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_LIB_ScalableStaticAnalysis_CORE_SERIALIZATION_JSONFORMAT_JSONENTITYSUMMARYENCODING_H
#define LLVM_CLANG_LIB_ScalableStaticAnalysis_CORE_SERIALIZATION_JSONFORMAT_JSONENTITYSUMMARYENCODING_H

#include "clang/ScalableStaticAnalysis/Core/EntityLinker/EntitySummaryEncoding.h"
#include "clang/ScalableStaticAnalysis/Core/Serialization/JSONFormat.h"
#include "llvm/Support/JSON.h"

#include <map>

namespace clang::ssaf {

class EntitySummaryMerger;

class JSONEntitySummaryEncoding final : public EntitySummaryEncoding {
  friend JSONFormat;

public:
  llvm::Error
  patch(const std::map<EntityId, EntityId> &EntityResolutionTable) override;

  llvm::Error merge(const SummaryName &Name, EntitySummaryEncoding &Other,
                    EntityIdTable &IdTable) override;

  llvm::Error
  patchAndMerge(const SummaryName &Name, EntitySummaryEncoding &Other,
                const std::map<EntityId, EntityId> &EntityResolutionTable,
                EntityIdTable &IdTable) override;

private:
  /// Prints \p Summary as the compact text that writing it as a JSON value
  /// gives.
  explicit JSONEntitySummaryEncoding(const llvm::json::Object &Summary);

  /// Keeps \p CompactText, which must be the compact text that printing its
  /// JSON value gives (see isCanonicalJSON).
  explicit JSONEntitySummaryEncoding(std::string CompactText)
      : Text(std::move(CompactText)) {}

  /// Parses the stored text back into a JSON value.
  llvm::Expected<llvm::json::Value> parse() const;

  /// Merges \p FromData, a summary \p Name as a JSON value, into this one
  /// with \p Merger.
  llvm::Error mergeValue(const SummaryName &Name,
                         const EntitySummaryMerger &Merger,
                         const llvm::json::Value &FromData,
                         EntityIdTable &IdTable);

  llvm::Error patchEntityIdObject(llvm::json::Object &Obj,
                                  const std::map<EntityId, EntityId> &Table,
                                  llvm::json::Value *AtVal);
  llvm::Error patchRegularObject(llvm::json::Object &Obj,
                                 const std::map<EntityId, EntityId> &Table);
  llvm::Error patchObject(llvm::json::Object &Obj,
                          const std::map<EntityId, EntityId> &Table);
  llvm::Error patchValue(llvm::json::Value &V,
                         const std::map<EntityId, EntityId> &Table);

  /// Patches \p Text, the compact text printing a JSON value gives (as Text
  /// is), as patchValue patches the value, into \p Out: the text printing
  /// the patched value gives, without building the value. \returns false if
  /// an entity id object is not one patchValue patches (it tells the error).
  static bool patchCompactText(llvm::StringRef Text,
                               const std::map<EntityId, EntityId> &Table,
                               std::string &Out);

  /// The summary object, as compact JSON text.
  std::string Text;

  /// Whether a duplicate is merged into this summary.
  bool Merged = false;
  /// The text this summary started from, once a merge changed it.
  std::string Original;
};

} // namespace clang::ssaf

#endif // LLVM_CLANG_LIB_ScalableStaticAnalysis_CORE_SERIALIZATION_JSONFORMAT_JSONENTITYSUMMARYENCODING_H
