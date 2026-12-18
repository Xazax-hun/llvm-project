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
//  the penalty concentrates (SARIF). See UnsafetyScoreReport.h and
//  UnsafetyScoreHeatMap.h.
//
//===----------------------------------------------------------------------===//

#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScoreAnalysis.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScoreHeatMap.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScoreReport.h"
#include "clang/ScalableStaticAnalysis/Core/Model/EntityName.h"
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

cl::opt<std::string>
    LinkUnitName("link-unit",
                 cl::desc("The name of the link unit in the report "
                          "(default: the stem of the input file)"),
                 cl::value_desc("name"), cl::cat(ReportCategory));

cl::opt<unsigned> Top("top",
                      cl::desc("How many files and functions to rank (0: "
                               "all; default 10)"),
                      cl::init(10), cl::cat(ReportCategory));

cl::opt<std::string> HeatMapPath(
    "heatmap",
    cl::desc("Also write a heat map of where the penalty is charged to this "
             "file, in SARIF 2.1.0"),
    cl::value_desc("path"), cl::cat(ReportCategory));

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
  for (StringRef Path : {StringRef(OutputPath), StringRef(HeatMapPath)})
    if (Path != "-" && sys::fs::is_regular_file(Path))
      fail("output file '{0}' already exists", Path);

  if (TextFlag && Format.getNumOccurrences() && Format != OutputFormat::Text)
    fail("--text and --format=json are both given");

  UnsafetyScoreConfig Config = loadConfig(ConfigPath);

  FormatFile Input = FormatFile::fromInputPath(InputPath);
  Expected<WPASuite> Suite = Input.Format->readWPASuite(Input.Path);
  if (!Suite)
    fail(Suite.takeError());
  Expected<const UnsafetyScoreResult &> Result =
      Suite->get<UnsafetyScoreResult>();
  if (!Result)
    fail(Result.takeError());

  // Summaries do not name their entities: the names are decoded from their
  // USRs.
  std::vector<std::string> Names =
      nameEntitiesFromUSRs(*Result, Suite->getIdTable());

  UnsafetyScoreHeatMap HeatMap;
  Expected<UnsafetyScoreReport> Report = computeUnsafetyScoreReport(
      *Result, Config, Top, HeatMapPath.empty() ? nullptr : &HeatMap, Names);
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
    if (Error Err = compareWithBaseline(*Report, *Baseline))
      fail(std::move(Err));
  }
  for (const std::string &W : Report->Warnings)
    WithColor::warning(errs(), getToolName()) << W << "\n";

  // On failure, what this run wrote is removed: an output is a regular
  // file only if this run created it (see above).
  std::vector<StringRef> Written;
  auto Write = [&](StringRef Path, function_ref<void(raw_ostream &)> Print) {
    std::error_code EC;
    raw_fd_ostream OS(Path, EC, sys::fs::OF_TextWithCRLF);
    if (!EC) {
      Written.push_back(Path);
      Print(OS);
      OS.flush();
      EC = OS.error();
      OS.clear_error();
    }
    if (!EC)
      return;
    for (StringRef W : Written)
      if (W != "-" && sys::fs::is_regular_file(W))
        sys::fs::remove(W);
    fail("cannot write '{0}': {1}", Path, EC.message());
  };
  Write(OutputPath, [&](raw_ostream &OS) {
    if (TextFlag || Format == OutputFormat::Text)
      printText(OS, *Report);
    else
      OS << formatv("{0:2}", toJSON(*Report)) << "\n";
  });
  if (!HeatMapPath.empty())
    Write(HeatMapPath, [&](raw_ostream &OS) {
      OS << formatv("{0:2}", heatMapToSARIF(HeatMap)) << "\n";
    });
  return 0;
}
