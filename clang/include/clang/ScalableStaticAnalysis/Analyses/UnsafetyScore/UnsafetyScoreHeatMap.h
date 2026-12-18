//===- UnsafetyScoreHeatMap.h -----------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The heat map of the unsafety score: where the penalty of a report
// concentrates, line by line, as SARIF for editors and code review tools.
// The report computes it with the score (computeUnsafetyScoreReport), so it
// counts exactly what the score counts: the parts of charges that cost,
// weighted as in the score, outside excluded files.
//
// Each charge is where it is charged ("paid"): a body obligation where it
// is, a call (and an indirect call) at the call, a fallback at the
// definition of its function. Locations are those of the result: the line
// where the macro expansion is for an obligation in a macro. Files are named
// as the report matches them: relative to the root of the configuration if
// under it, absolute otherwise.
//
// The SARIF 2.1.0 document has one run and one result per line that costs,
// whose rule ("unsafety/<category>", or "unsafety/indirect-call") is the
// category that costs the most there (the first in order on a tie), whose
// level is "error" from HeatErrorThreshold millipoints, "warning" from
// HeatWarningThreshold, "note" below, and whose message lists the penalty
// and the obligations that cost by category; its properties hold the same
// ("penalty" as a string of millipoints, "counts"). Files under the root
// have relative URIs with uriBaseId "%SRCROOT%", which the run's
// originalUriBaseIds resolves to the root (when the configuration has one),
// others file:// URIs. clang::SarifDocumentWriter is not used: it needs a
// SourceManager with the contents of the files, and the report only has
// their paths and lines.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREHEATMAP_H
#define LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREHEATMAP_H

#include "llvm/ADT/StringRef.h"
#include "llvm/Support/JSON.h"
#include <cstdint>
#include <map>
#include <string>
#include <utility>

namespace clang::ssaf {

/// The SARIF levels of a line of the heat map, in millipoints.
constexpr uint64_t HeatErrorThreshold = 10000;
constexpr uint64_t HeatWarningThreshold = 3000;

/// What costs at a place of the heat map.
struct HeatCell {
  /// In millipoints.
  uint64_t Penalty = 0;
  /// The obligations that cost, and the indirect calls.
  uint64_t Unsafe = 0;
  /// Category ("indirect-call" for indirect calls) -> how many cost, and
  /// their penalty.
  std::map<std::string, uint64_t> Counts;
  std::map<std::string, uint64_t> Penalties;

  void add(llvm::StringRef Category, uint64_t N, uint64_t P);
};

struct UnsafetyScoreHeatMap {
  /// (file, line) -> what costs there.
  std::map<std::pair<std::string, unsigned>, HeatCell> Lines;
  /// The root of the configuration (absolute), if any: what %SRCROOT% is.
  std::string Root;
};

/// \returns the SARIF document of \p H.
llvm::json::Value heatMapToSARIF(const UnsafetyScoreHeatMap &H);

} // namespace clang::ssaf

#endif // LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREHEATMAP_H
