//===- EntitySummaryMerger.cpp --------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "clang/ScalableStaticAnalysis/Core/EntityLinker/EntitySummaryMerger.h"
#include "llvm/ADT/STLExtras.h"

using namespace clang;
using namespace ssaf;

LLVM_DEFINE_REGISTRY_EX(CLANG_ABI_EXPORT,
                        clang::ssaf::EntitySummaryMergerRegistry)

std::unique_ptr<EntitySummaryMerger>
ssaf::makeEntitySummaryMerger(llvm::StringRef SummaryName) {
  for (const auto &Entry : EntitySummaryMergerRegistry::entries())
    if (Entry.getName() == SummaryName)
      return Entry.instantiate();
  return nullptr;
}

bool ssaf::hasEntitySummaryMerger(llvm::StringRef SummaryName) {
  return llvm::any_of(
      EntitySummaryMergerRegistry::entries(),
      [&](const auto &Entry) { return Entry.getName() == SummaryName; });
}
