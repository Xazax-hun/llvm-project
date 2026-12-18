//===- UnsafetyScoreReport.h ------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The report step of the unsafety score: it applies the configuration of a
// project (UnsafetyScoreConfig) to the UnsafetyScoreResult of a link unit and
// computes the penalty and how it breaks down (UnsafetyScoreReport). The
// configuration file, the patterns, the sections of the report and the
// baseline are described in UnsafetyScore.md.
//
// How a charge is scored, for each part of it (one category, one verdict):
//  1. Charges in an excluded file go to the excluded tally, not the score.
//  2. api-fallback charges count only if the exported API is open (`open_api`
//     says so for their file or function); otherwise they are "not counted".
//  3. The verdict: that of the mechanism that decides it whatever the
//     configuration, otherwise the most favorable of the conditional
//     mechanisms in force for the file of the charge (a family is in force
//     where it is configured and the file is neither one of its excluded
//     files nor listed by one of its expectations files).
//  4. An unsafe part is "allowlisted" by the first entry that
//     lists its category and matches
//      - every owner of the charge (its code is in trusted functions; for a
//        fallback, the functions defined where it is charged), or
//      - for a call, its callee (the function the call names), and for a
//        fallback of a function without a definition, that function:
//        all of it, what the callee forwards its parameters to included; or
//      - for a Bounds, Cast or Union export, each of its roots (the
//        functions whose own obligation it is, ChargedObligation::Roots),
//        each by some entry; the first of those in the configuration is
//        credited.
//  5. An unsafe part costs the weight of its category; discharged, trapped,
//     allowlisted and not counted parts cost nothing (their weight is
//     reported as credit). An indirect call costs its `base` weight (the
//     "indirect-call" row of the matrix); what its callee may do with its
//     arguments is charged as Lifetime, Bounds and Escape obligations.
//
// A function (ChargedEntity::Defined, outside excluded files, those of one
// name counted once) is unsafe in a category if a part of it that costs is
// charged to a charge it owns (ChargedObligation::Owners) outside excluded
// files, and unsafe if it is unsafe in some category or owns an indirect
// call that costs.
//
// What is trusted is listed: the allowlist entries, the owner classes
// (Mechanism::OwnerInvariant) with what they discharge, keyed by class
// (ChargedObligation::Trusts), the trusted annotations of the link unit and
// those of code outside it (Mechanism::UncheckedAnnotation) and the entries
// of the extraction configuration (Mechanism::Configured, ConfiguredTrap)
// with what they discharge. Annotations that are not trusted are counted
// by kind and reason.
//
// Allowlist entries match the readable names of entities, decoded from their
// USRs (getReadableNameFromUSR): an entry matches an entity whose name, or
// one of its enclosing scopes, matches it, so `WTF::RefPtr` covers every
// member of every specialization of `RefPtr`. An entity with internal
// linkage only matches an entry whose `file` matches the file it is declared
// in.
//
// TODO(FU-3): a small flat penalty per line of code for the undefined
// behavior the obligations do not model would be a weight here, applied per
// component; the result does not carry line counts yet.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREREPORT_H
#define LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREREPORT_H

#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScoreAnalysis.h"
#include "clang/ScalableStaticAnalysis/Core/Model/EntityIdTable.h"
#include "clang/ScalableStaticAnalysis/Core/Model/EntityName.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/GlobPattern.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/raw_ostream.h"
#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace clang::ssaf {

struct UnsafetyScoreHeatMap;

constexpr unsigned NumObligationCategories =
    static_cast<unsigned>(ObligationCategory::Escape) + 1;

/// The version of what the analysis charges (the extraction and the
/// whole-program step), and of the format of its summaries and results, to
/// bump whenever they change for the same code. What each version changed is
/// in the git history of this line.
/// Version 31: no reported uses ("rp") nor "lists_defined" in the files.
constexpr unsigned UnsafetyScoreAnalysisVersion = 31;

/// A pattern of the configuration, a path or a name: an llvm::GlobPattern,
/// as the patterns of the extraction configuration are.
class ScorePattern {
public:
  static llvm::Expected<ScorePattern> create(llvm::StringRef Text);

  llvm::StringRef text() const { return *Text; }
  /// What every string it matches starts with.
  llvm::StringRef literalPrefix() const { return Glob.prefix(); }
  /// The only string it matches, if it matches only one.
  std::optional<std::string> asLiteral() const { return Glob.asLiteral(); }
  bool match(llvm::StringRef S) const { return Glob.match(S); }

private:
  ScorePattern(std::shared_ptr<const std::string> Text, llvm::GlobPattern Glob)
      : Text(std::move(Text)), Glob(std::move(Glob)) {}

  /// Shared, as the pattern refers to it.
  std::shared_ptr<const std::string> Text;
  llvm::GlobPattern Glob;
};

struct UnsafetyScoreConfig {
  struct Weights {
    std::array<uint64_t, NumObligationCategories> Category;
    /// The weight of an indirect call.
    uint64_t IndirectBase = 100;

    Weights() { Category.fill(1000); }
    uint64_t of(ObligationCategory C) const {
      return Category[static_cast<unsigned>(C)];
    }
  };

  struct Component {
    std::string Name;
    std::vector<ScorePattern> Paths;
  };

  /// A path an expectations file lists, and where.
  struct ExpectedFile {
    std::string Path;
    std::string Source;
    unsigned Line = 0;
    /// Whether the expectations file it is listed in is optional: it may
    /// list only files of other link units.
    bool Optional = false;
  };

  struct Family {
    Mechanism By;
    std::vector<ScorePattern> ExcludedFiles;
    /// The paths each expectations file lists (with their prefix), by file.
    std::vector<std::pair<std::string, std::vector<ExpectedFile>>> Expectations;
    llvm::StringSet<> ExpectedPaths;
  };

  struct OpenApi {
    bool All = false;
    std::vector<ScorePattern> Paths;
    /// Matched against the readable names of the functions.
    std::vector<ScorePattern> Functions;
  };

  struct AllowlistEntry {
    ScorePattern Name;
    std::optional<ScorePattern> File = std::nullopt;
    std::array<bool, NumObligationCategories> Categories = {};
    bool IndirectCalls = false;
    std::vector<std::string> Discharges = {};
    std::string Justification = {};
    std::string Owner = {};

    /// What identifies the entry in reports: its name, and its file if any.
    std::string key() const;
  };

  unsigned Version = 1;
  /// The root as the configuration writes it, and resolved (absolute), or
  /// empty.
  std::string RootAsWritten;
  std::string Root;
  Weights Weight;
  std::vector<Component> Components;
  std::vector<Family> Conditional;
  OpenApi Api;
  std::vector<ScorePattern> Exclude;
  std::vector<AllowlistEntry> Allowlist;

  /// SHA-256 of the configuration file and of the expectations files.
  std::string Fingerprint;
  /// Each section as it was parsed, in a canonical text (the root as
  /// written, the allowlist without justifications and owners, the
  /// expectations files by their SHA-256), keyed by section name.
  std::map<std::string, std::string> SectionTexts;

  /// Reads a file the configuration refers to.
  using FileReader =
      llvm::function_ref<llvm::Expected<std::string>(llvm::StringRef Path)>;

  /// Parses and validates the configuration \p Text of the file \p Path
  /// (named in errors; a relative root is relative to its directory).
  static llvm::Expected<UnsafetyScoreConfig>
  parse(llvm::StringRef Text, llvm::StringRef Path, FileReader Read);

  /// The path of \p File for matching: relative to the root if under it.
  llvm::StringRef relativePath(llvm::StringRef File) const;
  bool isUnderRoot(llvm::StringRef File) const;

  /// \returns the index of the component of \p RelPath, if any, and in
  /// \p Tie another component that matches it as specifically, if any.
  std::optional<unsigned>
  componentOf(llvm::StringRef RelPath,
              std::optional<unsigned> *Tie = nullptr) const;
  bool isExcluded(llvm::StringRef RelPath) const;
  /// \returns whether the conditional mechanism \p M is in force in the file.
  bool isInForce(Mechanism M, llvm::StringRef RelPath) const;
};

/// An amount of obligations and their penalty.
struct ScoreTally {
  uint64_t Obligations = 0;
  uint64_t Penalty = 0;
  void add(uint64_t N, uint64_t P);
  void add(const ScoreTally &O) { add(O.Obligations, O.Penalty); }
  bool operator==(const ScoreTally &O) const {
    return Obligations == O.Obligations && Penalty == O.Penalty;
  }
};

/// One cell of the category × outcome matrix.
struct ScoreCell {
  uint64_t Obligations = 0;
  /// What the obligations cost.
  uint64_t Penalty = 0;
  /// What they would cost if they were unsafe and they do not.
  uint64_t Credit = 0;
  void add(const ScoreCell &O);
};

/// The row of the matrix of the indirect calls, whose "obligations" are the
/// calls.
constexpr llvm::StringLiteral IndirectCallRow = "indirect-call";

struct ScoreSection {
  uint64_t Penalty = 0;
  /// Every obligation, whatever its verdict (not the indirect calls).
  uint64_t Obligations = 0;
  /// The obligations that cost: unsafe.
  uint64_t Unsafe = 0;
  /// Category, or IndirectCallRow, -> outcome ("unsafe",
  /// "discharged:<mechanism>", "trapped:<mechanism>", "allowlisted",
  /// "not-counted").
  std::map<std::string, std::map<std::string, ScoreCell>> Matrix;
  /// Charge origin -> what costs: body-fallback is the cost of unknown
  /// callers, api-fallback of the open API, indirect-call of unknown callees
  /// (whose "obligations" are the calls).
  std::map<std::string, ScoreTally> Origins;

  void add(const ScoreSection &O);
  /// \returns category (or IndirectCallRow) -> what costs.
  std::map<std::string, ScoreTally> byCategory() const;
  /// \returns how many indirect calls there are.
  uint64_t indirectCalls() const;
  /// The credit of the cells whose outcome starts with \p OutcomePrefix.
  uint64_t credit(llvm::StringRef OutcomePrefix) const;
};

struct UnsafetyScoreReport {
  /// How many of the functions scored are unsafe (see the file comment).
  struct FunctionCounts {
    /// The functions defined outside excluded files, those of one name
    /// (as Top functions names them) counted once.
    uint64_t Scored = 0;
    /// Those charged something that costs: an unsafe obligation, or an
    /// indirect call. The others are fully safe.
    uint64_t Unsafe = 0;
    /// Category, or "indirect-call", -> how many are charged an unsafe
    /// obligation of it (an indirect call that costs), each category listed.
    std::map<std::string, uint64_t> ByCategory;

    void add(const FunctionCounts &O);
  };
  struct Component {
    std::string Name;
    /// Its charges and those of the components nested in it.
    ScoreSection Total;
    /// Its functions (by the file of their definition) and those of the
    /// components nested in it.
    FunctionCounts Functions;
  };
  struct Ranked {
    std::string Name;
    std::string Component;
    uint64_t Penalty = 0;
    uint64_t Unsafe = 0;
  };
  struct AllowlistCredit {
    std::string Key;
    std::string Owner;
    std::vector<std::string> Discharges;
    /// The entities and files of the link unit it matches, and the first
    /// few of their names.
    uint64_t Entities = 0;
    uint64_t Files = 0;
    std::vector<std::string> Examples;
    uint64_t Obligations = 0;
    uint64_t Penalty = 0;
  };
  /// What an owner class is trusted for (Mechanism::OwnerInvariant): the
  /// obligations it discharges (dereferencing what it keeps alive, storing
  /// what it owns), and what they would cost otherwise. The
  /// specializations of a class template share its name and definition, so
  /// they are credited together.
  struct OwnerInvariantCredit {
    /// Its readable name (with its file if it has internal linkage).
    std::string Name;
    /// Where it is defined (relative to the root).
    std::string File;
    unsigned Line = 0;
    unsigned Column = 0;
    uint64_t Obligations = 0;
    uint64_t Penalty = 0;
  };
  /// An annotation of a definition of the link unit, or an annotation of
  /// code outside the link unit, trusted unchecked (UnsafetyScoreModel.md,
  /// Annotations).
  struct Annotation {
    /// "noescape", "nonnull" (`_Nonnull` or `returns_nonnull` on the result
    /// of a function outside the link unit, or of the type of a pointer to a
    /// function or block; one obligation per call relying on it),
    /// "lifetimebound", or "never_null" and "trapped" for a smart pointer of
    /// the extraction configuration (one obligation per dereference it
    /// decides), "allocator" for an allocator of the extraction
    /// configuration (one obligation per store of what it returns).
    std::string Kind;
    /// The readable name of the function (with its file if it has internal
    /// linkage), or of the declaration outside the link unit trusted (a
    /// function, or what holds a pointer to a function).
    std::string Name;
    /// The parameter annotated, if any (not the implicit object parameter,
    /// nor for a declaration outside the link unit, whose parameters are
    /// credited together).
    std::optional<unsigned> Param;
    /// The name of the parameter, if it has one.
    std::string ParamName;
    /// Where it is declared (relative to the root): for an annotation of a
    /// definition, where the function is defined.
    std::string File;
    unsigned Line = 0;
    unsigned Column = 0;
    /// Whether its credit is given.
    bool Trusted = false;
    /// "checked" for a trusted `noescape`, why an untrusted one is not
    /// trusted ("disabled", "fired", "not analyzed" where the analysis does
    /// not run), "unchecked" for a `lifetimebound`, or, for an annotation of
    /// code outside the link unit,
    /// "outside-link-unit" (a function the link unit does not define) or
    /// "callee-unknown" (the type of a pointer to a function or block), and
    /// "configured" for an entry of the extraction configuration.
    std::string Check;
    /// For an annotation outside the link unit and an entry of the
    /// extraction configuration: the
    /// obligations outside excluded files it discharges, and what they would
    /// cost otherwise.
    uint64_t Obligations = 0;
    uint64_t Credit = 0;
  };
  /// A boundary function of the extraction configuration charged something
  /// (AnnotationKind::Boundary): what its callers are not charged is
  /// charged in its body. The specializations of a template share a place
  /// and are listed once; overloads are listed apart.
  struct BoundaryFunction {
    std::string Name;
    /// The pattern of `boundary_functions` that matches it.
    std::string Pattern;
    std::string File;
    unsigned Line = 0;
    unsigned Column = 0;
    /// The unsafe obligations charged in it, and their penalty.
    uint64_t Unsafe = 0;
    uint64_t Penalty = 0;
  };
  /// The boundary functions outside excluded files.
  struct Boundaries {
    /// How many definitions (by place) the patterns match.
    unsigned Matched = 0;
    /// The patterns that match some, sorted.
    std::vector<std::string> Patterns;
    /// What is charged in all of them.
    uint64_t Unsafe = 0;
    uint64_t Penalty = 0;
    /// Those charged something, by penalty, then by place and name.
    std::vector<BoundaryFunction> Functions;
  };
  struct Change {
    uint64_t Before = 0;
    uint64_t After = 0;
    int64_t delta() const;
  };
  struct Delta {
    std::string BaselineFingerprint;
    std::string BaselineLinkUnit;
    bool ConfigChanged = false;
    /// The sections of the configuration (SectionTexts) that differ.
    std::vector<std::string> ChangedSections;
    /// The version of the analysis of the baseline, if it is not
    /// UnsafetyScoreAnalysisVersion: the change is then also the analysis'.
    std::optional<unsigned> BaselineAnalysisVersion;
    /// Whether the translation units of the baseline used other extraction
    /// configurations (ExtractionConfigs): the change is then also theirs.
    bool ExtractionConfigChanged = false;
    Change Penalty;
    Change ExcludedPenalty;
    Change AllowlistCredit;
    std::map<std::string, Change> Components;
    /// By category, and IndirectCallRow.
    std::map<std::string, Change> Categories;
  };

  /// The link unit, as the tool names it (its input file).
  std::string LinkUnit;
  std::string Fingerprint;
  std::map<std::string, std::string> SectionTexts;
  std::string RootAsWritten;
  UnsafetyScoreConfig::Weights Weight;
  std::vector<std::string> InForce;
  /// How much of the exported API is open: "closed", "partial" (some paths
  /// or functions) or "open".
  std::string OpenApi = "closed";
  /// The translation units of the link unit, as their marker entities count
  /// them (TranslationUnitMarkerUSR).
  unsigned TranslationUnits = 0;
  /// UnsafetyScoreResult::SignedOverflowDefined: how many of them define
  /// signed overflow (-fwrapv), so that their wrapping arithmetic is not
  /// charged. Noted only when not 0.
  unsigned SignedOverflowDefined = 0;
  /// UnsafetyScoreResult::RelaxedAliasing: how many of them drop the
  /// aliasing rules (-fno-strict-aliasing), so that their pointer casts
  /// between integer types of the same representation are not charged.
  /// Noted only when not 0.
  unsigned RelaxedAliasing = 0;
  /// UnsafetyScoreResult::ExtractionConfigs: the extraction configurations
  /// of the translation units (by fingerprint), each with how many
  /// translation units used it. More than one configuration, or some
  /// translation units without one, is warned about. What their entries
  /// decide is listed with the annotations trusted (Annotations, check
  /// "configured").
  std::map<std::string, unsigned> ExtractionConfigs;
  /// UnsafetyScoreResult::SystemRoots: what the translation units trusted
  /// as system code. More than one set is warned about.
  std::vector<SystemRootSet> SystemRoots;

  ScoreSection Total;
  /// What costs in excluded files (unsafe obligations and indirect calls).
  ScoreTally Excluded;
  /// How many functions are unsafe.
  FunctionCounts Functions;
  /// Sorted by name; parents are made for nested components that have none,
  /// and "(unassigned)" holds the files no component matches.
  std::vector<Component> Components;
  std::vector<Ranked> TopFiles;
  std::vector<Ranked> TopFunctions;
  std::vector<AllowlistCredit> Allowlist;
  /// Sorted by credit, then by name and place.
  std::vector<OwnerInvariantCredit> OwnerInvariants;
  /// The trusted annotations outside excluded files, sorted by place, kind,
  /// name and parameter. The specializations of a template share a place
  /// and are listed once, trusted if any is.
  std::vector<Annotation> Annotations;
  /// The untrusted ones, counted likewise: (kind, Annotation::Check) -> how
  /// many.
  std::map<std::pair<std::string, std::string>, uint64_t> Untrusted;
  Boundaries Boundary;
  std::vector<std::string> Warnings;
  std::optional<Delta> Compared;
};

/// \returns the readable name of the entity whose USR is \p USR, as
/// reports name entities and allowlists match them: its enclosing
/// namespaces, classes and functions and its own name, separated by "::",
/// without template arguments, parameters or the inline namespace of the
/// library's ABI (`std::__1`), so that every specialization and overload of
/// a function shares it. Unnamed scopes are "(anonymous namespace)",
/// "(lambda)" and "(anonymous)", and a conversion function is
/// "operator (conversion)". A USR does not always say where a record named
/// in a template argument ends, so the name of an entity of a template
/// specialized with a lambda may have more scopes; empty if nothing is
/// understood. The file of a declaration with internal linkage is dropped.
/// \p Suffix is that of the entity name: for a parameter, whose USR is its
/// function's, its index from 1, named "(parameter N)" with N from 0.
std::string getReadableNameFromUSR(llvm::StringRef USR,
                                   llvm::StringRef Suffix = "");

/// \returns the names of the entities of \p Result, indexed like
/// Result.Entities: the name getReadableNameFromUSR decodes from their
/// entity name in \p Ids.
std::vector<std::string> nameEntitiesFromUSRs(const UnsafetyScoreResult &Result,
                                              const EntityIdTable &Ids);

/// Computes the report of \p Result under \p Config, its entities named
/// \p Names (as nameEntitiesFromUSRs names them). Only the \p Top files and
/// functions that cost the most are kept, all if 0. Fails if no line of an
/// expectations file matches a file of the result. Also fills \p HeatMap, if
/// given (see UnsafetyScoreHeatMap.h).
llvm::Expected<UnsafetyScoreReport>
computeUnsafetyScoreReport(const UnsafetyScoreResult &Result,
                           const UnsafetyScoreConfig &Config, unsigned Top,
                           UnsafetyScoreHeatMap *HeatMap = nullptr,
                           llvm::ArrayRef<std::string> Names = {});

/// Compares \p Report with the report \p Baseline (in JSON, as toJSON writes
/// it) and records the changes in Report.Compared.
llvm::Error compareWithBaseline(UnsafetyScoreReport &Report,
                                const llvm::json::Value &Baseline);

/// The report in JSON. 64-bit amounts (obligations, penalties, credits, in
/// millipoints) are strings of decimal digits, as JSON numbers above 2^53 are
/// not exact everywhere; deltas are strings with a sign.
llvm::json::Value toJSON(const UnsafetyScoreReport &Report);

/// The report for humans: points with three decimals.
void printText(llvm::raw_ostream &OS, const UnsafetyScoreReport &Report);

} // namespace clang::ssaf

#endif // LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREREPORT_H
