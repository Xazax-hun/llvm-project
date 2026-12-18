//===- UnsafetyScoreHeatMap.cpp -------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The heat map of the unsafety score; see UnsafetyScoreHeatMap.h.
//
//===----------------------------------------------------------------------===//

#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScoreHeatMap.h"
#include "UnsafetyScoreUtils.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScoreReport.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/Path.h"
#include <vector>

using namespace clang;
using namespace ssaf;
using llvm::json::Array;
using llvm::json::Object;
using llvm::json::Value;

void HeatCell::add(llvm::StringRef Category, uint64_t N, uint64_t P) {
  addTo(Penalty, P);
  addTo(Unsafe, N);
  addTo(Counts[Category.str()], N);
  addTo(Penalties[Category.str()], P);
}

//===----------------------------------------------------------------------===//
// SARIF
//===----------------------------------------------------------------------===//

/// \returns \p Path as the path of a URI: percent-encoded but for unreserved
/// characters and '/', and with a leading '/' if it is absolute.
static std::string uriPath(llvm::StringRef Path) {
  std::string URI;
  if (llvm::sys::path::is_absolute(Path) && !Path.starts_with("/"))
    URI += "/";
  for (char C : Path) {
    if (llvm::isAlnum(C) || llvm::StringRef("-._~/").contains(C))
      URI += C;
    else
      URI += "%" + llvm::utohexstr(static_cast<unsigned char>(C),
                                   /*LowerCase=*/false, /*Width=*/2);
  }
  return URI;
}

/// \returns the URI of \p File, relative to %SRCROOT% if it is relative.
static Object artifactLocation(llvm::StringRef File) {
  if (llvm::sys::path::is_absolute(File))
    return Object{{"uri", "file://" + uriPath(File)}};
  return Object{{"uri", uriPath(File)}, {"uriBaseId", "%SRCROOT%"}};
}

/// The categories the rules are for, in order.
static std::vector<std::string> ruleCategories() {
  std::vector<std::string> Out;
  for (unsigned I = 0; I < NumObligationCategories; ++I)
    Out.push_back(toString(static_cast<ObligationCategory>(I)).str());
  Out.push_back("indirect-call");
  return Out;
}

static Object countsToJSON(const HeatCell &Cell) {
  Object Counts;
  for (const auto &[K, N] : Cell.Counts)
    Counts[K] = N;
  return Counts;
}

llvm::json::Value ssaf::heatMapToSARIF(const UnsafetyScoreHeatMap &H) {
  std::vector<std::string> Categories = ruleCategories();
  Array Rules;
  for (const std::string &C : Categories)
    Rules.push_back(
        Object{{"id", "unsafety/" + C},
               {"shortDescription",
                Object{{"text", C == "indirect-call"
                                    ? std::string("Indirect calls that cost")
                                    : "Unsafe " + C + " obligations"}}}});

  Array Results;
  for (const auto &[Key, Cell] : H.Lines) {
    const auto &[File, Line] = Key;
    // The category that costs the most, the first on a tie.
    unsigned Rule = 0;
    uint64_t Most = 0;
    bool Any = false;
    for (auto [I, C] : llvm::enumerate(Categories)) {
      auto It = Cell.Penalties.find(C);
      if (It == Cell.Penalties.end())
        continue;
      if (!Any || It->second > Most) {
        Rule = I;
        Most = It->second;
        Any = true;
      }
    }
    std::string Message = llvm::formatv("{0} points of unsafety charged here: ",
                                        Points{Cell.Penalty});
    bool First = true;
    for (const std::string &C : Categories) {
      auto It = Cell.Counts.find(C);
      if (It == Cell.Counts.end())
        continue;
      Message += (First ? "" : ", ") + C + " x" + std::to_string(It->second);
      First = false;
    }
    Object Physical{{"artifactLocation", artifactLocation(File)}};
    if (Line)
      Physical["region"] = Object{{"startLine", Line}};
    llvm::StringRef Level = Cell.Penalty >= HeatErrorThreshold     ? "error"
                            : Cell.Penalty >= HeatWarningThreshold ? "warning"
                                                                   : "note";
    Results.push_back(Object{
        {"ruleId", "unsafety/" + Categories[Rule]},
        {"ruleIndex", Rule},
        {"level", Level},
        {"message", Object{{"text", Message}}},
        {"locations", Array{Object{{"physicalLocation", std::move(Physical)}}}},
        {"properties", Object{{"penalty", std::to_string(Cell.Penalty)},
                              {"counts", countsToJSON(Cell)}}}});
  }
  Object Run{
      {"tool", Object{{"driver", Object{{"name", "clang-ssaf-unsafety-report"},
                                        {"rules", std::move(Rules)}}}}},
      {"automationDetails", Object{{"id", "unsafety-heatmap/paid/"}}},
      {"results", std::move(Results)}};
  // A base URI ends with '/'.
  if (!H.Root.empty())
    Run["originalUriBaseIds"] = Object{
        {"%SRCROOT%",
         Object{{"uri",
                 "file://" + uriPath(H.Root) +
                     (llvm::StringRef(H.Root).ends_with("/") ? "" : "/")}}}};
  return Object{{"$schema", "https://docs.oasis-open.org/sarif/sarif/v2.1.0/"
                            "cos02/schemas/sarif-schema-2.1.0.json"},
                {"version", "2.1.0"},
                {"runs", Array{std::move(Run)}}};
}
