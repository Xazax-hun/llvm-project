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
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScoreReport.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/Path.h"
#include <functional>
#include <vector>

using namespace clang;
using namespace ssaf;
using llvm::json::Array;
using llvm::json::Object;
using llvm::json::Value;

static void addTo(uint64_t &Into, uint64_t N) {
  Into = llvm::SaturatingAdd(Into, N);
}

void HeatCell::add(llvm::StringRef Category, uint64_t N, uint64_t P) {
  addTo(Penalty, P);
  addTo(Unsafe, N);
  addTo(Counts[Category.str()], N);
  addTo(Penalties[Category.str()], P);
}

void HeatCell::add(const HeatCell &O) {
  addTo(Penalty, O.Penalty);
  addTo(Unsafe, O.Unsafe);
  for (const auto &[K, N] : O.Counts)
    addTo(Counts[K], N);
  for (const auto &[K, P] : O.Penalties)
    addTo(Penalties[K], P);
}

llvm::StringRef UnsafetyScoreHeatMap::getName(View V) {
  switch (V) {
  case Paid:
    return "paid";
  case ComesFrom:
    return "comes-from";
  case NumViews:
    break;
  }
  llvm_unreachable("unknown View");
}

static constexpr UnsafetyScoreHeatMap::View Views[] = {
    UnsafetyScoreHeatMap::Paid, UnsafetyScoreHeatMap::ComesFrom};

/// Millipoints as points with three decimals.
static std::string points(uint64_t Millipoints) {
  std::string S;
  llvm::raw_string_ostream OS(S);
  OS << Millipoints / 1000 << "."
     << llvm::format("%03u", unsigned(Millipoints % 1000));
  return S;
}

//===----------------------------------------------------------------------===//
// LCOV
//===----------------------------------------------------------------------===//

void ssaf::writeLCOV(llvm::raw_ostream &OS, const UnsafetyScoreHeatMap &H,
                     UnsafetyScoreHeatMap::View V) {
  // Test names are identifiers.
  std::string Name = UnsafetyScoreHeatMap::getName(V).str();
  llvm::replace(Name, '-', '_');
  OS << "TN:" << Name << "\n";
  const auto &Lines = H.Views[V].Lines;
  for (auto It = Lines.begin(); It != Lines.end();) {
    const std::string &File = It->first.first;
    std::string Record;
    llvm::raw_string_ostream RS(Record);
    unsigned Found = 0, Hit = 0;
    for (; It != Lines.end() && It->first.first == File; ++It) {
      unsigned Line = It->first.second;
      if (!Line)
        continue;
      // Points, rounded up.
      uint64_t Hits =
          It->second.Penalty / 1000 + (It->second.Penalty % 1000 != 0);
      RS << "DA:" << Line << "," << Hits << "\n";
      ++Found;
      Hit += Hits != 0;
    }
    if (Found)
      OS << "SF:" << File << "\n"
         << Record << "LF:" << Found << "\nLH:" << Hit << "\nend_of_record\n";
  }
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

  Array Runs;
  for (UnsafetyScoreHeatMap::View V : Views) {
    llvm::StringRef Name = UnsafetyScoreHeatMap::getName(V);
    Array Results;
    for (const auto &[Key, Cell] : H.Views[V].Lines) {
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
      std::string Message =
          points(Cell.Penalty) + " points " +
          (V == UnsafetyScoreHeatMap::Paid ? "of unsafety charged here: "
                                           : "of unsafety coming from here: ");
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
          {"locations",
           Array{Object{{"physicalLocation", std::move(Physical)}}}},
          {"properties", Object{{"view", Name},
                                {"penalty", std::to_string(Cell.Penalty)},
                                {"counts", countsToJSON(Cell)}}}});
    }
    Object Run{{"tool",
                Object{{"driver", Object{{"name", "clang-ssaf-unsafety-report"},
                                         {"rules", Array(Rules)}}}}},
               {"automationDetails",
                Object{{"id", ("unsafety-heatmap/" + Name + "/").str()}}},
               {"results", std::move(Results)}};
    // A base URI ends with '/'.
    if (!H.Root.empty())
      Run["originalUriBaseIds"] = Object{
          {"%SRCROOT%",
           Object{{"uri",
                   "file://" + uriPath(H.Root) +
                       (llvm::StringRef(H.Root).ends_with("/") ? "" : "/")}}}};
    Runs.push_back(std::move(Run));
  }
  return Object{{"$schema", "https://docs.oasis-open.org/sarif/sarif/v2.1.0/"
                            "cos02/schemas/sarif-schema-2.1.0.json"},
                {"version", "2.1.0"},
                {"runs", std::move(Runs)}};
}

//===----------------------------------------------------------------------===//
// Treemap
//===----------------------------------------------------------------------===//

namespace {

struct TreeNode {
  llvm::StringRef Kind;
  std::string Path;
  std::array<HeatCell, UnsafetyScoreHeatMap::NumViews> Cells;
  std::map<std::string, TreeNode> Children;

  TreeNode &child(llvm::StringRef Name, llvm::StringRef ChildKind,
                  std::string ChildPath) {
    TreeNode &C = Children[Name.str()];
    if (C.Kind.empty()) {
      C.Kind = ChildKind;
      C.Path = std::move(ChildPath);
    }
    return C;
  }

  Value toJSON(llvm::StringRef Name) const {
    Object Obj{{"name", Name.str()}, {"path", Path}, {"kind", Kind}};
    for (UnsafetyScoreHeatMap::View V : Views) {
      const HeatCell &Cell = Cells[V];
      Obj[UnsafetyScoreHeatMap::getName(V)] =
          Object{{"penalty", Cell.Penalty},
                 {"unsafe", Cell.Unsafe},
                 {"counts", countsToJSON(Cell)}};
    }
    if (Kind != "function") {
      Array A;
      for (const auto &[ChildName, C] : Children)
        A.push_back(C.toJSON(ChildName));
      Obj["children"] = std::move(A);
    }
    return Obj;
  }
};

} // namespace

llvm::json::Value ssaf::heatMapToTreemap(const UnsafetyScoreHeatMap &H) {
  TreeNode Root;
  Root.Kind = "directory";
  for (UnsafetyScoreHeatMap::View V : Views) {
    for (const auto &[Key, Cell] : H.Views[V].Functions) {
      const auto &[File, Function] = Key;
      llvm::SmallVector<llvm::StringRef, 8> Components;
      llvm::StringRef(File).split(Components, '/', -1, /*KeepEmpty=*/false);
      TreeNode *Node = &Root;
      Node->Cells[V].add(Cell);
      std::string Path;
      // Absolute paths are under "/", relative ones under the root.
      if (llvm::StringRef(File).starts_with("/")) {
        Path = "/";
        Node = &Node->child("/", "directory", Path);
        Node->Cells[V].add(Cell);
      }
      for (auto [I, Component] : llvm::enumerate(Components)) {
        if (!Path.empty() && Path.back() != '/')
          Path += '/';
        Path += Component;
        bool IsFile = I + 1 == Components.size();
        Node = &Node->child(Component, IsFile ? "file" : "directory", Path);
        Node->Cells[V].add(Cell);
      }
      Node->child(Function, "function", Path).Cells[V].add(Cell);
    }
  }
  return Object{{"version", 1},
                {"unit", "millipoints"},
                {"unattributed", H.Unattributed},
                {"excluded_sources", H.ExcludedSources},
                {"root", Root.toJSON("")}};
}

//===----------------------------------------------------------------------===//
// Files
//===----------------------------------------------------------------------===//

/// The files of the heat map, in the order they are written.
static constexpr llvm::StringLiteral HeatMapFiles[] = {
    "paid.info", "comes-from.info", "heatmap.sarif", "treemap.json"};

static std::string heatMapPath(llvm::StringRef Dir, llvm::StringRef Name) {
  llvm::SmallString<256> Path(Dir);
  llvm::sys::path::append(Path, Name);
  return Path.str().str();
}

llvm::Error ssaf::checkHeatMapOutputs(llvm::StringRef Dir) {
  if (llvm::sys::fs::exists(Dir) && !llvm::sys::fs::is_directory(Dir))
    return llvm::createStringError("heat map directory '%s' is not a directory",
                                   Dir.str().c_str());
  for (llvm::StringRef Name : HeatMapFiles) {
    std::string Path = heatMapPath(Dir, Name);
    if (llvm::sys::fs::exists(Path))
      return llvm::createStringError("heat map file '%s' already exists",
                                     Path.c_str());
  }
  return llvm::Error::success();
}

llvm::Error ssaf::writeHeatMap(const UnsafetyScoreHeatMap &H,
                               llvm::StringRef Dir) {
  if (llvm::Error Err = checkHeatMapOutputs(Dir))
    return Err;
  if (std::error_code EC = llvm::sys::fs::create_directories(Dir))
    return llvm::createStringError(EC, "cannot create '%s': %s",
                                   Dir.str().c_str(), EC.message().c_str());
  using Writer = std::function<void(llvm::raw_ostream &)>;
  Writer Writers[] = {
      [&](llvm::raw_ostream &OS) {
        writeLCOV(OS, H, UnsafetyScoreHeatMap::Paid);
      },
      [&](llvm::raw_ostream &OS) {
        writeLCOV(OS, H, UnsafetyScoreHeatMap::ComesFrom);
      },
      [&](llvm::raw_ostream &OS) {
        OS << llvm::formatv("{0:2}", heatMapToSARIF(H)) << "\n";
      },
      [&](llvm::raw_ostream &OS) {
        OS << llvm::formatv("{0:2}", heatMapToTreemap(H)) << "\n";
      },
  };
  // On failure, none of the files is left behind.
  std::vector<std::string> Written;
  auto Fail = [&](const std::string &Path, std::error_code EC) {
    for (const std::string &W : Written)
      llvm::sys::fs::remove(W);
    return llvm::createStringError(EC, "cannot write '%s': %s", Path.c_str(),
                                   EC.message().c_str());
  };
  for (auto [Name, Write] : llvm::zip_equal(HeatMapFiles, Writers)) {
    std::string Path = heatMapPath(Dir, Name);
    std::error_code EC;
    llvm::raw_fd_ostream OS(Path, EC, llvm::sys::fs::OF_Text);
    if (EC)
      return Fail(Path, EC);
    Written.push_back(Path);
    Write(OS);
    OS.close();
    if (OS.has_error()) {
      EC = OS.error();
      OS.clear_error();
      return Fail(Path, EC);
    }
  }
  return llvm::Error::success();
}
