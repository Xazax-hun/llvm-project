//===- UnsafetyScoreHeatMap.h -----------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The heat map of the unsafety score: where the penalty of a report
// concentrates, by line, file, directory and function. The report computes
// it with the score (computeUnsafetyScoreReport), so it counts exactly what
// the score counts: the parts of charges that cost (unsafe),
// weighted as in the score; discharged, trapped, allowlisted and not counted
// parts, and charges in excluded files, are not in it.
//
// Each charge is where it is charged ("paid"): a body obligation where it
// is, a call (and an indirect call) at the call, a fallback at the
// definition of its function. Attributed to the function the report
// attributes the charge to (top functions). What a call charges for the
// exports of its callee is shown at the call, not where the callee has them:
// the call is what the caller can change.
//
// Locations are those of the result: a line of a file, the line where the
// macro expansion is for an obligation in a macro, so that the expansions on
// a line add up. Files are named as the report matches them: relative to the
// root of the configuration if under it, absolute otherwise. Excluded files
// do not appear.
//
// writeHeatMap writes, in a directory:
//
//  - paid.info: an LCOV tracefile (TN:, SF:, DA:<line>,<hits>,
//    LF:, LH:, end_of_record), for coverage viewers (genhtml, VS Code
//    Coverage Gutters): a line that costs is "covered", with hits = its
//    penalty in points rounded up (1000 millipoints = 1 hit), so that the
//    viewer highlights the lines that cost and shows how much as their hit
//    count, which genhtml also sorts and aggregates per file and directory.
//    A line whose obligations weigh 0 has 0 hits (shown uncovered).
//    Line 0 (a fallback of a function without a definition) is left out,
//    and so is a file with no other line. The test name is "paid".
//
//  - heatmap.sarif: SARIF 2.1.0, one run, one result per line that
//    costs, whose rule ("unsafety/<category>", or "unsafety/indirect-call")
//    is the category that costs the most there (the first in order on a
//    tie), whose level is "error" from HeatErrorThreshold millipoints,
//    "warning" from HeatWarningThreshold, "note" below, and whose message
//    lists the penalty and the obligations that cost by category; its
//    properties hold the same ("penalty" as a string of millipoints,
//    "counts"). Files under the root have relative URIs with uriBaseId
//    "%SRCROOT%", which the run's originalUriBaseIds resolves to the root
//    (when the configuration has one), others file:// URIs.
//    clang::SarifDocumentWriter is not used: it needs a SourceManager with
//    the contents of the files, and the report only has their paths and
//    lines.
//
//  - treemap.json: a tree for treemap visualizers:
//
//      {"version": 1, "unit": "millipoints", "root": <node>}
//      <node> = {"name": "dom", "path": "WebCore/dom",
//                "kind": "directory" | "file" | "function",
//                "paid": <value>,
//                "children": [<node>, ...]}      (not for functions)
//      <value> = {"penalty": <millipoints>, "unsafe": <obligations>,
//                 "counts": {"<category>": <obligations>, ...,
//                            "indirect-call": <calls>}}
//
//    The root is the directory "" (path ""); a directory or file holds the
//    sum of what is under it; the children of a file are the functions its
//    charges are attributed to (the path of a function is that of its
//    file, its name the function's). Paths are split at '/', empty
//    components dropped; absolute paths are under the directory "/" (path
//    "/"), and keep their leading '/'. Children are sorted by name. Amounts
//    are JSON numbers (unlike the report, whose amounts are strings):
//    visualizers need numbers; those above 2^53 are not exact everywhere.
//
// Everything is sorted: the output is the same for the same result and
// configuration.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREHEATMAP_H
#define LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREHEATMAP_H

#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/raw_ostream.h"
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
  void add(const HeatCell &O);
};

struct UnsafetyScoreHeatMap {
  /// (file, line) -> what costs there.
  std::map<std::pair<std::string, unsigned>, HeatCell> Lines;
  /// (file, function) -> what costs in the file attributed to the function.
  std::map<std::pair<std::string, std::string>, HeatCell> Functions;
  /// The root of the configuration (absolute), if any: what %SRCROOT% is.
  std::string Root;
};

/// Writes the LCOV tracefile of \p H.
void writeLCOV(llvm::raw_ostream &OS, const UnsafetyScoreHeatMap &H);

/// \returns the SARIF document of \p H.
llvm::json::Value heatMapToSARIF(const UnsafetyScoreHeatMap &H);

/// \returns the treemap of \p H.
llvm::json::Value heatMapToTreemap(const UnsafetyScoreHeatMap &H);

/// Fails if the heat map cannot be written in \p Dir: one of its files
/// exists, or \p Dir is not a directory.
llvm::Error checkHeatMapOutputs(llvm::StringRef Dir);

/// Writes the files of \p H in the directory \p Dir, created if needed.
/// Fails as checkHeatMapOutputs, or if a file cannot be written, in which
/// case the files it wrote are removed.
llvm::Error writeHeatMap(const UnsafetyScoreHeatMap &H, llvm::StringRef Dir);

} // namespace clang::ssaf

#endif // LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREHEATMAP_H
