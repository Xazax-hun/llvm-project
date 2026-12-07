//===- EntitySummaryMerger.h ------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// An entity with External linkage (an inline function, a template
// instantiation) may have a summary in several translation units. By default
// the EntityLinker keeps the summary of the first one it links, so the result
// depends on the link order when the summaries differ (e.g. because the
// translation units are compiled with different options). A summary kind can
// register an EntitySummaryMerger to combine them instead:
//
//   static EntitySummaryMergerRegistry::Add<MyMerger>
//       RegisterMerger(MySummary::Name, "Merges MySummary across TUs");
//
// keyed by the name of the summary.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_SCALABLESTATICANALYSIS_CORE_ENTITYLINKER_ENTITYSUMMARYMERGER_H
#define LLVM_CLANG_SCALABLESTATICANALYSIS_CORE_ENTITYLINKER_ENTITYSUMMARYMERGER_H

#include "clang/Support/Compiler.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Registry.h"
#include <memory>

namespace clang::ssaf {

class EntitySummary;

/// Merges the summaries that several translation units give for one entity.
class EntitySummaryMerger {
public:
  virtual ~EntitySummaryMerger() = default;

  /// Merges \p From into \p Into, both summaries of the kind the merger is
  /// registered for, with their EntityIds resolved to the link unit. The
  /// result must not depend on the order in which summaries are merged. The
  /// EntityLinker only merges encodings of the same serialization format.
  virtual void merge(EntitySummary &Into, const EntitySummary &From) const = 0;

  /// Whether merging into a summary one it already includes, the summary it
  /// started from or one merged into it, leaves it as it is. A linker may
  /// then skip merging a duplicate whose encoding equals one of those.
  virtual bool isIdempotent() const { return false; }
};

using EntitySummaryMergerRegistry = llvm::Registry<EntitySummaryMerger>;

/// \returns the merger registered for the summary named \p SummaryName, or
/// null if there is none.
std::unique_ptr<EntitySummaryMerger>
makeEntitySummaryMerger(llvm::StringRef SummaryName);

/// \returns whether a merger is registered for the summary named
/// \p SummaryName.
bool hasEntitySummaryMerger(llvm::StringRef SummaryName);

} // namespace clang::ssaf

LLVM_DECLARE_REGISTRY_EX(CLANG_ABI_EXPORT,
                         clang::ssaf::EntitySummaryMergerRegistry)

#endif // LLVM_CLANG_SCALABLESTATICANALYSIS_CORE_ENTITYLINKER_ENTITYSUMMARYMERGER_H
