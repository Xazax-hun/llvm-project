//===- SSAFUnsafetyReport.cpp - SSAF Unsafety Score Report Tool -----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
//  The report step of the unsafety score: reads the WPA suite with the
//  UnsafetyScoreResult of a link unit (clang-ssaf-analyzer -a
//  UnsafetyScoreResult), applies the configuration of the project, and
//  writes the report in JSON (the source of truth, which a later report can
//  compare itself with) or as text, and, with --heatmap, a heat map of where
//  the penalty concentrates. See UnsafetyScoreReport.h and
//  UnsafetyScoreHeatMap.h.
//
//===----------------------------------------------------------------------===//

#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScoreAnalysis.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScoreHeatMap.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScoreReport.h"
#include "clang/ScalableStaticAnalysis/Core/Serialization/SerializationFormat.h"
#include "clang/ScalableStaticAnalysis/Core/WholeProgramAnalysis/WPASuite.h"
#include "clang/ScalableStaticAnalysis/SSAFForceLinker.h" // IWYU pragma: keep
#include "clang/ScalableStaticAnalysis/Tool/Utils.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/InitLLVM.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/WithColor.h"
#include "llvm/Support/raw_ostream.h"
#include <string>

using namespace llvm;
using namespace clang::ssaf;

namespace {

cl::OptionCategory ReportCategory("clang-ssaf-unsafety-report options");

cl::opt<std::string> InputPath(cl::Positional,
                               cl::desc("<WPA suite with UnsafetyScoreResult>"),
                               cl::Required, cl::cat(ReportCategory));

cl::opt<std::string> ConfigPath("config",
                                cl::desc("The YAML configuration of the "
                                         "project (defaults if omitted)"),
                                cl::value_desc("path"),
                                cl::cat(ReportCategory));

cl::opt<std::string>
    BaselinePath("baseline",
                 cl::desc("A JSON report to compare the report with"),
                 cl::value_desc("path"), cl::cat(ReportCategory));

cl::opt<std::string> OutputPath("o", cl::desc("Output file (default: stdout)"),
                                cl::value_desc("path"), cl::init("-"),
                                cl::cat(ReportCategory));

enum class OutputFormat { JSON, Text };

cl::opt<OutputFormat> Format(
    "format", cl::desc("Output format"),
    cl::values(clEnumValN(OutputFormat::JSON, "json",
                          "JSON, the source of truth (default)"),
               clEnumValN(OutputFormat::Text, "text", "Text for humans")),
    cl::init(OutputFormat::JSON), cl::cat(ReportCategory));

cl::opt<bool> TextFlag("text", cl::desc("Alias for --format=text"),
                       cl::cat(ReportCategory));

cl::opt<std::string> BaselineConfigPath(
    "baseline-config",
    cl::desc("The configuration of the baseline: the input is also scored "
             "under it, which attributes the change exactly to the "
             "configuration and the code"),
    cl::value_desc("path"), cl::cat(ReportCategory));

cl::opt<std::string>
    LinkUnitName("link-unit",
                 cl::desc("The name of the link unit in the report "
                          "(default: the stem of the input file)"),
                 cl::value_desc("name"), cl::cat(ReportCategory));

cl::opt<unsigned> Top("top",
                      cl::desc("How many files and functions to rank (0: "
                               "all; default 10)"),
                      cl::init(10), cl::cat(ReportCategory));

cl::opt<std::string> HeatMapDir(
    "heatmap",
    cl::desc("Also write a heat map of where the penalty concentrates in "
             "this directory: paid.info and comes-from.info (LCOV, by where "
             "it is charged and by where the obligations it stands for "
             "are), heatmap.sarif (SARIF 2.1.0) and treemap.json"),
    cl::value_desc("dir"), cl::cat(ReportCategory));

Expected<std::string> readFile(StringRef Path) {
  ErrorOr<std::unique_ptr<MemoryBuffer>> Buffer = MemoryBuffer::getFile(Path);
  if (!Buffer)
    return createStringError(Buffer.getError(), "cannot read '%s': %s",
                             Path.str().c_str(),
                             Buffer.getError().message().c_str());
  return (*Buffer)->getBuffer().str();
}

UnsafetyScoreConfig loadConfig(StringRef Path) {
  if (Path.empty()) {
    Expected<UnsafetyScoreConfig> Config =
        UnsafetyScoreConfig::parse("version: 1\n", "<default>", readFile);
    if (!Config)
      fail(Config.takeError());
    return std::move(*Config);
  }
  Expected<std::string> Text = readFile(Path);
  if (!Text)
    fail(Text.takeError());
  Expected<UnsafetyScoreConfig> Config =
      UnsafetyScoreConfig::parse(*Text, Path, readFile);
  if (!Config)
    fail(Config.takeError());
  return std::move(*Config);
}

} // namespace

int main(int argc, const char **argv) {
  InitLLVM X(argc, argv);
  initTool(argc, argv, "0.1", ReportCategory, "SSAF Unsafety Score Report");

  // Like the other SSAF tools, do not overwrite an output (a file; writing
  // to a device such as /dev/null is fine). Nothing is written unless every
  // output can be.
  if (OutputPath != "-" && sys::fs::is_regular_file(OutputPath))
    fail("output file '{0}' already exists", OutputPath);
  if (!HeatMapDir.empty())
    if (Error Err = checkHeatMapOutputs(HeatMapDir))
      fail(std::move(Err));
  if (!BaselineConfigPath.empty() && BaselinePath.empty())
    fail("--baseline-config needs --baseline");

  UnsafetyScoreConfig Config = loadConfig(ConfigPath);

  FormatFile Input = FormatFile::fromInputPath(InputPath);
  Expected<WPASuite> Suite = Input.Format->readWPASuite(Input.Path);
  if (!Suite)
    fail(Suite.takeError());
  Expected<const UnsafetyScoreResult &> Result =
      Suite->get<UnsafetyScoreResult>();
  if (!Result)
    fail(Result.takeError());

  UnsafetyScoreHeatMap HeatMap;
  Expected<UnsafetyScoreReport> Report = computeUnsafetyScoreReport(
      *Result, Config, Top, HeatMapDir.empty() ? nullptr : &HeatMap);
  if (!Report)
    fail(Report.takeError());
  Report->LinkUnit = LinkUnitName.empty() ? sys::path::stem(InputPath).str()
                                          : LinkUnitName.getValue();

  if (!BaselinePath.empty()) {
    Expected<std::string> Text = readFile(BaselinePath);
    if (!Text)
      fail(Text.takeError());
    Expected<json::Value> Baseline = json::parse(*Text);
    if (!Baseline)
      fail(Baseline.takeError());
    std::optional<UnsafetyScoreReport> Rescored;
    if (!BaselineConfigPath.empty()) {
      UnsafetyScoreConfig BaselineConfig = loadConfig(BaselineConfigPath);
      Expected<UnsafetyScoreReport> R =
          computeUnsafetyScoreReport(*Result, BaselineConfig, Top);
      if (!R)
        fail(R.takeError());
      Rescored = std::move(*R);
    }
    if (Error Err = compareWithBaseline(*Report, *Baseline,
                                        Rescored ? &*Rescored : nullptr))
      fail(std::move(Err));
  }
  for (const std::string &W : Report->Warnings)
    WithColor::warning(errs(), getToolName()) << W << "\n";

  // On failure, what this run wrote is removed: the output is a regular
  // file only if this run created it (see above).
  auto RemoveOutput = [] {
    if (OutputPath != "-" && sys::fs::is_regular_file(OutputPath))
      sys::fs::remove(OutputPath);
  };
  std::error_code EC;
  raw_fd_ostream OS(OutputPath, EC, sys::fs::OF_TextWithCRLF);
  if (EC)
    fail("cannot write '{0}': {1}", OutputPath, EC.message());
  if (TextFlag || Format == OutputFormat::Text)
    printText(OS, *Report);
  else
    OS << formatv("{0:2}", toJSON(*Report)) << "\n";
  OS.flush();
  if (OS.has_error()) {
    RemoveOutput();
    fail("cannot write '{0}': {1}", OutputPath, OS.error().message());
  }
  if (!HeatMapDir.empty())
    if (Error Err = writeHeatMap(HeatMap, HeatMapDir)) {
      RemoveOutput();
      fail(std::move(Err));
    }
  return 0;
}
