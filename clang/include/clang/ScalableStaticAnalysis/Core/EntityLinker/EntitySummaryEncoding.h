//===- EntitySummaryEncoding.h ----------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file defines the EntitySummaryEncoding class, which represents
// EntitySummary data in an encoded, format-specific form.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_SCALABLESTATICANALYSIS_CORE_ENTITYLINKER_ENTITYSUMMARYENCODING_H
#define LLVM_CLANG_SCALABLESTATICANALYSIS_CORE_ENTITYLINKER_ENTITYSUMMARYENCODING_H

#include "clang/ScalableStaticAnalysis/Core/Model/EntityId.h"
#include "clang/ScalableStaticAnalysis/Core/Model/SummaryName.h"
#include "llvm/Support/Error.h"
#include <map>

namespace clang::ssaf {

class EntityIdTable;

/// Represents EntitySummary data in its serialized, format-specific encoding.
///
/// This abstract base class allows the entity linker to manipulate serialized
/// entity summary data without knowing the exact schema of the EntitySummary
/// subclass. The primary operation is patching EntityId references when
/// entities are merged during linking.
class EntitySummaryEncoding {
public:
  virtual ~EntitySummaryEncoding() = default;

  /// Updates EntityId references in the encoded data.
  ///
  /// \param EntityResolutionTable Mapping from old EntityIds to new EntityIds.
  virtual llvm::Error
  patch(const std::map<EntityId, EntityId> &EntityResolutionTable) = 0;

  /// Merges into this encoding \p Other, the encoding that another
  /// translation unit gives for the summary \p Name of the same entity (see
  /// EntitySummaryMerger). Both are patched already, and \p IdTable is the
  /// entity table of the link unit. The default keeps this encoding.
  virtual llvm::Error merge(const SummaryName &Name,
                            EntitySummaryEncoding &Other,
                            EntityIdTable &IdTable) {
    return llvm::Error::success();
  }

  /// Patches \p Other with \p EntityResolutionTable and merges it into this
  /// encoding, which is patched already, as \c patch and then \c merge do.
  /// An encoding may do both at once, without writing out the patched
  /// \p Other; \p Other is not used afterwards.
  virtual llvm::Error
  patchAndMerge(const SummaryName &Name, EntitySummaryEncoding &Other,
                const std::map<EntityId, EntityId> &EntityResolutionTable,
                EntityIdTable &IdTable) {
    if (auto Err = Other.patch(EntityResolutionTable))
      return Err;
    return merge(Name, Other, IdTable);
  }
};

} // namespace clang::ssaf

#endif // LLVM_CLANG_SCALABLESTATICANALYSIS_CORE_ENTITYLINKER_ENTITYSUMMARYENCODING_H
