//===- UnsafetyScoreReport.cpp --------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The report step of the unsafety score; see UnsafetyScoreReport.h.
//
//===----------------------------------------------------------------------===//

#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScoreReport.h"
#include "UnsafetyScoreUtils.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScoreHeatMap.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/MathExtras.h"
#include <algorithm>
#include <limits>
#include <set>
#include <tuple>

using namespace clang;
using namespace ssaf;

/// The checks of the annotations trusted unchecked as code outside the link
/// unit (Mechanism::UncheckedAnnotation): of a function the link unit does
/// not define, and of the type of a pointer to a function or block called,
/// whose callee is not known.
static constexpr llvm::StringLiteral OutsideLinkUnit = "outside-link-unit";
static constexpr llvm::StringLiteral CalleeUnknown = "callee-unknown";
/// Of an entry of the extraction configuration (Mechanism::Configured,
/// ConfiguredTrap), which nothing checks.
static constexpr llvm::StringLiteral Configured = "configured";

/// \returns how text reports say the check \p Check of an annotation trusted
/// unchecked, if it is one.
static std::optional<llvm::StringRef> uncheckedLabel(llvm::StringRef Check) {
  if (Check == OutsideLinkUnit)
    return "unchecked (outside the link unit)";
  if (Check == CalleeUnknown)
    return "unchecked (callee unknown)";
  if (Check == Configured)
    return "unchecked (extraction configuration)";
  return std::nullopt;
}

//===----------------------------------------------------------------------===//
// Tallies
//===----------------------------------------------------------------------===//

void ScoreTally::add(uint64_t N, uint64_t P) {
  addTo(Obligations, N);
  addTo(Penalty, P);
}

void ScoreCell::add(const ScoreCell &O) {
  addTo(Obligations, O.Obligations);
  addTo(Penalty, O.Penalty);
  addTo(Credit, O.Credit);
}

void ScoreSection::add(const ScoreSection &O) {
  addTo(Penalty, O.Penalty);
  addTo(Obligations, O.Obligations);
  addTo(Unsafe, O.Unsafe);
  for (const auto &[Category, Row] : O.Matrix)
    for (const auto &[Outcome, Cell] : Row)
      Matrix[Category][Outcome].add(Cell);
  for (const auto &[K, T] : O.Origins)
    Origins[K].add(T);
}

std::map<std::string, ScoreTally> ScoreSection::byCategory() const {
  std::map<std::string, ScoreTally> Out;
  // By outcome rather than penalty: a weight may be 0.
  for (const auto &[Category, Row] : Matrix)
    for (const auto &[Outcome, Cell] : Row)
      if (Outcome == "unsafe")
        Out[Category].add(Cell.Obligations, Cell.Penalty);
  return Out;
}

uint64_t ScoreSection::indirectCalls() const {
  uint64_t Calls = 0;
  if (auto It = Matrix.find(IndirectCallRow.str()); It != Matrix.end())
    for (const auto &[Outcome, Cell] : It->second)
      addTo(Calls, Cell.Obligations);
  return Calls;
}

uint64_t ScoreSection::credit(llvm::StringRef OutcomePrefix) const {
  uint64_t Total = 0;
  for (const auto &[Category, Row] : Matrix)
    for (const auto &[Outcome, Cell] : Row)
      if (llvm::StringRef(Outcome).starts_with(OutcomePrefix))
        addTo(Total, Cell.Credit);
  return Total;
}

void UnsafetyScoreReport::FunctionCounts::add(const FunctionCounts &O) {
  addTo(Scored, O.Scored);
  addTo(Unsafe, O.Unsafe);
  for (const auto &[K, N] : O.ByCategory)
    addTo(ByCategory[K], N);
}

int64_t UnsafetyScoreReport::Change::delta() const {
  constexpr uint64_t Max = std::numeric_limits<int64_t>::max();
  if (After >= Before)
    return static_cast<int64_t>(std::min(After - Before, Max));
  return -static_cast<int64_t>(std::min(Before - After, Max));
}

/// The credit of the conditional mechanisms in \p S.
static uint64_t conditionalCredit(const ScoreSection &S) {
  uint64_t Total = 0;
  for (Mechanism M : ConditionalMechanisms)
    for (Verdict V : {Verdict::Discharged, Verdict::Trapped})
      addTo(Total, S.credit((toString(V) + ":" + toString(M)).str()));
  return Total;
}

/// \returns whether \p Name or one of its enclosing scopes matches \p P.
static bool matchesScope(const ScorePattern &P, llvm::StringRef Name) {
  if (P.match(Name))
    return true;
  for (size_t Pos = Name.rfind("::"); Pos != llvm::StringRef::npos;
       Pos = Name.rfind("::")) {
    Name = Name.take_front(Pos);
    if (P.match(Name))
      return true;
  }
  return false;
}

//===----------------------------------------------------------------------===//
// Computing the report
//===----------------------------------------------------------------------===//

namespace {

constexpr llvm::StringLiteral Unassigned = "(unassigned)";
/// How many warnings of one kind are given, and how many names an allowlist
/// entry shows.
constexpr size_t MaxWarnings = 20;
constexpr size_t MaxExamples = 3;

class ReportBuilder {
public:
  ReportBuilder(const UnsafetyScoreResult &R, const UnsafetyScoreConfig &C,
                UnsafetyScoreHeatMap *Heat, llvm::ArrayRef<std::string> Names)
      : R(R), C(C), Heat(Heat), Names(Names) {}

  llvm::Expected<UnsafetyScoreReport> build(unsigned Top);

private:
  struct FileInfo {
    std::string Rel;
    bool Excluded = false;
    std::string Component;
    std::array<bool, std::size(ConditionalMechanisms)> InForce = {};
  };

  using Covers =
      llvm::function_ref<bool(const UnsafetyScoreConfig::AllowlistEntry &)>;

  bool inForce(const FileInfo &F, Mechanism M) const {
    for (auto [I, Cond] : llvm::enumerate(ConditionalMechanisms))
      if (Cond == M)
        return F.InForce[I];
    return false;
  }

  /// The verdict of a part and what decides it, given which conditional
  /// mechanisms are in force.
  std::pair<Verdict, Mechanism>
  verdict(Mechanism By, llvm::ArrayRef<ConditionalVerdict> Conditional,
          llvm::function_ref<bool(Mechanism)> InForce) const {
    if (By != Mechanism::None)
      return {getVerdict(By), By};
    // A conditional mechanism discharges, or else traps.
    std::pair<Verdict, Mechanism> Best = {Verdict::Unsafe, Mechanism::None};
    for (const ConditionalVerdict &CV : Conditional)
      if (InForce(CV.By) && (Best.first == Verdict::Unsafe ||
                             (Best.first == Verdict::Trapped &&
                              CV.getVerdict() == Verdict::Discharged)))
        Best = {CV.getVerdict(), CV.By};
    return Best;
  }

  /// The index of \p Id in R.Entities, if it is named.
  std::optional<unsigned> entityIndex(EntityId Id) const {
    if (const ChargedEntity *E = R.getEntity(Id))
      return E - R.Entities.data();
    return std::nullopt;
  }

  /// The entries that match the entity \p Id, in order.
  llvm::ArrayRef<unsigned> entriesOf(EntityId Id) const {
    if (std::optional<unsigned> I = entityIndex(Id))
      return EntityEntries[*I];
    return {};
  }

  /// The name of \p Id for reports, with its file if it has internal
  /// linkage.
  std::string displayName(EntityId Id) const {
    const ChargedEntity *E = R.getEntity(Id);
    if (!E || nameOf(*E).empty())
      return "(unnamed)";
    if (E->Internal && E->File)
      return (nameOf(*E) + " (" + Files[*E->File].Rel + ")").str();
    return nameOf(*E).str();
  }

  /// The name of \p E, one of R.Entities.
  llvm::StringRef nameOf(const ChargedEntity &E) const {
    size_t I = &E - R.Entities.data();
    return I < Names.size() ? llvm::StringRef(Names[I]) : llvm::StringRef();
  }

  void matchAllowlist();

  /// Lists the annotations of the result outside excluded files and the
  /// annotations outside the link unit credited (UncheckedCredits) into
  /// \p Out: the trusted ones, and how many untrusted ones of each kind and
  /// check there are.
  void listAnnotations(UnsafetyScoreReport &Out) const {
    // By place, kind, name and parameter: the specializations of a template
    // share them, trusted if any is, as copies are.
    std::map<std::tuple<std::string, unsigned, unsigned, std::string,
                        std::string, std::optional<unsigned>>,
             UnsafetyScoreReport::Annotation>
        Listed;
    auto List = [&](UnsafetyScoreReport::Annotation A) {
      auto Key =
          std::make_tuple(A.File, A.Line, A.Column, A.Kind, A.Name, A.Param);
      auto [It, Inserted] = Listed.try_emplace(Key, A);
      if (Inserted)
        return;
      // Credits add up.
      UnsafetyScoreReport::Annotation &Old = It->second;
      uint64_t Obligations = Old.Obligations, Credit = Old.Credit;
      addTo(Obligations, A.Obligations);
      addTo(Credit, A.Credit);
      if (std::make_pair(!A.Trusted, A.Check) <
          std::make_pair(!Old.Trusted, Old.Check))
        Old = std::move(A);
      Old.Obligations = Obligations;
      Old.Credit = Credit;
    };
    for (const AnnotationRecord &Rec : R.Annotations) {
      const CheckedAnnotation &CA = Rec.Annotation;
      const FileInfo &F = Files[Rec.At.File];
      if (F.Excluded)
        continue;
      UnsafetyScoreReport::Annotation A;
      A.Kind = toString(CA.Kind).str();
      A.Name = displayName(Rec.Function);
      if (CA.Param != ImplicitObjectParam)
        A.Param = CA.Param;
      A.ParamName = CA.ParamName;
      A.File = F.Rel;
      A.Line = Rec.At.Line;
      A.Column = Rec.At.Column;
      A.Trusted = CA.Trusted;
      if (CA.Kind == AnnotationKind::Boundary)
        continue;
      if (CA.Kind == AnnotationKind::LifetimeBound)
        A.Check = "unchecked";
      else if (CA.Trusted)
        A.Check = "checked";
      else
        A.Check = CA.Reason.empty() ? "untrusted" : CA.Reason;
      List(std::move(A));
    }
    for (const auto &[Key, A] : UncheckedCredits)
      List(A);
    for (auto &[Key, A] : Listed) {
      if (A.Trusted)
        Out.Annotations.push_back(std::move(A));
      else
        ++Out.Untrusted[{A.Kind, A.Check}];
    }
  }

  /// \returns the first entry that covers and matches every owner of \p Ch.
  std::optional<unsigned> ownersEntry(const ChargedObligation &Ch,
                                      Covers Cover) const {
    if (!Ch.Owners)
      return std::nullopt;
    const std::vector<EntityId> &Owners = R.Owners[*Ch.Owners];
    for (unsigned E : entriesOf(Owners.front())) {
      if (!Cover(C.Allowlist[E]))
        continue;
      if (llvm::all_of(llvm::drop_begin(Owners), [&](EntityId Id) {
            return llvm::is_contained(entriesOf(Id), E);
          }))
        return E;
    }
    return std::nullopt;
  }

  /// \returns the first entry, in the configuration, covering a root of the
  /// slot of category \p Cat of \p Ch, if every root of it is matched by an
  /// entry that covers.
  std::optional<unsigned> rootsEntry(const ChargedObligation &Ch,
                                     ObligationCategory Cat,
                                     Covers Cover) const {
    std::optional<unsigned> Slot = getRootedSlot(Cat);
    if (!Slot || !Ch.Roots[*Slot])
      return std::nullopt;
    std::optional<unsigned> First;
    for (EntityId Id : R.Owners[*Ch.Roots[*Slot]]) {
      llvm::ArrayRef<unsigned> Entries = entriesOf(Id);
      const unsigned *E = llvm::find_if(
          Entries, [&](unsigned E) { return Cover(C.Allowlist[E]); });
      if (E == Entries.end())
        return std::nullopt;
      First = First ? std::min(*First, *E) : *E;
    }
    return First;
  }

  bool apiIsOpen(const ChargedObligation &Ch, const FileInfo &F) const {
    if (C.Api.All)
      return true;
    if (llvm::any_of(C.Api.Paths,
                     [&](const ScorePattern &P) { return P.match(F.Rel); }))
      return true;
    // The function of the fallback: its callee, or every function defined
    // where it is charged (the specializations of a template).
    auto Opens = [&](EntityId Id) {
      const ChargedEntity *E = R.getEntity(Id);
      return E && llvm::any_of(C.Api.Functions, [&](const ScorePattern &P) {
               return matchesScope(P, nameOf(*E));
             });
    };
    if (Ch.Callee)
      return Opens(*Ch.Callee);
    return Ch.Owners && llvm::all_of(R.Owners[*Ch.Owners], Opens);
  }

  /// The function a charge is attributed to.
  std::string functionOf(const ChargedObligation &Ch) const {
    if (Ch.Owners) {
      std::string Best;
      for (EntityId Id : R.Owners[*Ch.Owners]) {
        std::string Name = displayName(Id);
        if (Best.empty() || Name < Best)
          Best = std::move(Name);
      }
      return Best;
    }
    if (Ch.Callee)
      return displayName(*Ch.Callee);
    return "(unknown)";
  }

  void charge(const ChargedObligation &Ch);
  /// Marks the functions owning \p Ch unsafe in \p Bit (of
  /// CountedFunction::Unsafe), unless it is charged in an excluded file.
  void markUnsafe(const ChargedObligation &Ch, const FileInfo &F,
                  unsigned Bit) {
    if (F.Excluded || !Ch.Owners)
      return;
    for (EntityId Id : R.Owners[*Ch.Owners])
      if (auto It = FunctionOf.find(Id); It != FunctionOf.end())
        CountedFunctions[It->second].Unsafe |= Bit;
  }
  /// Finds the functions to count (CountedFunctions, FunctionOf).
  void findFunctions();
  /// Counts the functions into \p Out, in total and per component.
  void countFunctions(UnsafetyScoreReport &Out) const;
  /// Adds to the heat map an obligation (or an indirect call) of \p Ch that
  /// costs \p Weight.
  void heat(const ChargedObligation &Ch, const FileInfo &F,
            llvm::StringRef Category, uint64_t Weight);
  void rankCost(const ChargedObligation &Ch, const FileInfo &F,
                const std::string &Function, uint64_t Unsafe, uint64_t Penalty);
  /// Lists the boundary functions into \p Out, warning about patterns that
  /// match too much.
  void listBoundaries(UnsafetyScoreReport &Out);
  void credit(unsigned Entry, const FileInfo &F, uint64_t N, uint64_t W) {
    if (F.Excluded)
      return;
    addTo(Credits[Entry].Obligations, N);
    addTo(Credits[Entry].Penalty, W);
  }
  /// Credits the owner class \p Id with \p N obligations weighing \p W,
  /// together with the classes of the same name and definition. (The
  /// analysis, and the reader of its result, trust only classes it locates.)
  void creditOwner(EntityId Id, uint64_t N, uint64_t W) {
    UnsafetyScoreReport::OwnerInvariantCredit Key;
    Key.Name = displayName(Id);
    const ChargedEntity *E = R.getEntity(Id);
    if (E && E->OwnerInvariant) {
      Key.File = Files[E->OwnerInvariant->File].Rel;
      Key.Line = E->OwnerInvariant->Line;
      Key.Column = E->OwnerInvariant->Column;
    }
    auto [It, Inserted] = OwnerCredits.try_emplace(
        std::tie(Key.Name, Key.File, Key.Line, Key.Column));
    if (Inserted)
      It->second = std::move(Key);
    addTo(It->second.Obligations, N);
    addTo(It->second.Penalty, W);
  }
  /// Credits the declaration outside the link unit (or holding a pointer to
  /// a callee not known) \p Id, whose annotation of kind \p Kind discharges
  /// \p N obligations weighing \p W, together with the declarations of the
  /// same name, place and kind.
  void creditUnchecked(EntityId Id, llvm::StringRef Kind, uint64_t N,
                       uint64_t W) {
    UnsafetyScoreReport::Annotation Key;
    Key.Kind = Kind.str();
    Key.Name = displayName(Id);
    const ChargedEntity *E = R.getEntity(Id);
    if (E && E->TrustedAt) {
      Key.File = Files[E->TrustedAt->File].Rel;
      Key.Line = E->TrustedAt->Line;
      Key.Column = E->TrustedAt->Column;
    }
    Key.Trusted = true;
    // Nothing checks the extraction configuration.
    if (Kind == "never_null" || Kind == "trapped" || Kind == "allocator")
      Key.Check = Configured.str();
    else
      Key.Check =
          (E && E->TrustedHolder ? CalleeUnknown : OutsideLinkUnit).str();
    auto [It, Inserted] = UncheckedCredits.try_emplace(
        std::tie(Key.File, Key.Line, Key.Column, Key.Kind, Key.Name));
    if (Inserted)
      It->second = std::move(Key);
    addTo(It->second.Obligations, N);
    addTo(It->second.Credit, W);
  }
  void warn(llvm::StringRef Kind, std::string Message) {
    size_t &Count = WarningCounts[Kind.str()];
    if (++Count <= MaxWarnings)
      Warnings.push_back(std::move(Message));
  }

  const UnsafetyScoreResult &R;
  const UnsafetyScoreConfig &C;
  UnsafetyScoreHeatMap *Heat;
  llvm::ArrayRef<std::string> Names;

  std::vector<FileInfo> Files;
  std::vector<ScoreSection> FileSections;
  /// What would cost in excluded files.
  ScoreSection Excluded;
  /// The entries that match each entity of R.Entities, in order.
  std::vector<llvm::SmallVector<unsigned, 1>> EntityEntries;
  std::map<std::string, UnsafetyScoreReport::Ranked> FileCosts;
  std::map<std::string, UnsafetyScoreReport::Ranked> FunctionCosts;
  /// The pattern matching each boundary function (AnnotationKind::Boundary).
  llvm::DenseMap<EntityId, std::string> BoundaryPatterns;
  /// The unsafe obligations charged in each, and their penalty.
  llvm::DenseMap<EntityId, std::pair<uint64_t, uint64_t>> BoundaryCosts;
  /// The functions (and variables) charged something.
  llvm::DenseSet<EntityId> Charged;
  /// The functions counted (FunctionCounts), one per name: the component of
  /// each, and what it is unsafe in (a bit per category, and IndirectBit).
  struct CountedFunction {
    std::string Component;
    unsigned Unsafe = 0;
  };
  static constexpr unsigned IndirectBit = 1u << NumObligationCategories;
  std::vector<CountedFunction> CountedFunctions;
  /// The index in CountedFunctions of each function defined.
  llvm::DenseMap<EntityId, unsigned> FunctionOf;
  std::vector<UnsafetyScoreReport::AllowlistCredit> Credits;
  /// By name and place of definition.
  std::map<std::tuple<std::string, std::string, unsigned, unsigned>,
           UnsafetyScoreReport::OwnerInvariantCredit>
      OwnerCredits;
  /// By place, kind and name of the declaration.
  std::map<
      std::tuple<std::string, unsigned, unsigned, std::string, std::string>,
      UnsafetyScoreReport::Annotation>
      UncheckedCredits;
  std::vector<std::string> Warnings;
  std::map<std::string, size_t> WarningCounts;
};

void ReportBuilder::matchAllowlist() {
  EntityEntries.assign(R.Entities.size(), {});
  // Every name and enclosing scope of a named entity, with the entities that
  // have it: each entry is matched against these, not against every entity,
  // a literal one by lookup and a pattern against those that start with its
  // literal prefix.
  llvm::StringMap<llvm::SmallVector<unsigned, 1>> Scopes;
  for (auto [I, E] : llvm::enumerate(R.Entities)) {
    llvm::StringRef Name = nameOf(E);
    if (Name.empty())
      continue;
    while (true) {
      auto &Entities = Scopes[Name];
      if (Entities.empty() || Entities.back() != I)
        Entities.push_back(I);
      size_t Pos = Name.rfind("::");
      if (Pos == llvm::StringRef::npos)
        break;
      Name = Name.take_front(Pos);
    }
  }
  std::vector<llvm::StringRef> Sorted;
  Sorted.reserve(Scopes.size());
  for (const auto &Entry : Scopes)
    Sorted.push_back(Entry.getKey());
  llvm::sort(Sorted);

  for (auto [Index, E] : llvm::enumerate(C.Allowlist)) {
    UnsafetyScoreReport::AllowlistCredit &Credit = Credits[Index];
    llvm::SmallVector<unsigned, 8> Matched;
    auto AddScope = [&](llvm::StringRef Scope) {
      llvm::append_range(Matched, Scopes.find(Scope)->second);
    };
    if (std::optional<std::string> Literal = E.Name.asLiteral()) {
      // Without its escapes, as `WTF::RefPtr::operator\*`.
      if (Scopes.count(*Literal))
        AddScope(*Literal);
    } else {
      llvm::StringRef Prefix = E.Name.literalPrefix();
      for (auto It = llvm::lower_bound(Sorted, Prefix);
           It != Sorted.end() && It->starts_with(Prefix); ++It)
        if (E.Name.match(*It))
          AddScope(*It);
    }
    llvm::sort(Matched);
    Matched.erase(llvm::unique(Matched), Matched.end());
    std::set<unsigned> MatchedFiles;
    std::set<std::string> Names;
    uint64_t SkippedInternal = 0;
    for (unsigned I : Matched) {
      const ChargedEntity &Entity = R.Entities[I];
      std::optional<llvm::StringRef> Rel;
      if (Entity.File)
        Rel = Files[*Entity.File].Rel;
      if (E.File ? !Rel || !E.File->match(*Rel) : Entity.Internal) {
        SkippedInternal += !E.File;
        continue;
      }
      EntityEntries[I].push_back(Index);
      ++Credit.Entities;
      if (Entity.File)
        MatchedFiles.insert(*Entity.File);
      Names.insert(displayName(Entity.Id));
    }
    Credit.Files = MatchedFiles.size();
    for (const std::string &Name : Names) {
      if (Credit.Examples.size() == MaxExamples)
        break;
      Credit.Examples.push_back(Name);
    }
    if (!Credit.Entities)
      warn("unmatched allowlist entries",
           "allowlist entry '" + Credit.Key + "' (owner: " + Credit.Owner +
               ") matches no function or class of the link unit" +
               (SkippedInternal
                    ? " (it matches " + std::to_string(SkippedInternal) +
                          " with internal linkage, which needs a 'file')"
                    : ""));
  }
}

void ReportBuilder::rankCost(const ChargedObligation &Ch, const FileInfo &F,
                             const std::string &Function, uint64_t Unsafe,
                             uint64_t Penalty) {
  if (F.Excluded || (!Penalty && !Unsafe))
    return;
  if (Ch.Owners) {
    llvm::ArrayRef<EntityId> Owners = R.Owners[*Ch.Owners];
    Charged.insert(Owners.begin(), Owners.end());
    // What a boundary function is charged (its own obligations, and what
    // its callers are not), for the first of the copies owning it.
    for (EntityId Id : Owners)
      if (BoundaryPatterns.contains(Id)) {
        std::pair<uint64_t, uint64_t> &Cost = BoundaryCosts[Id];
        addTo(Cost.first, Unsafe);
        addTo(Cost.second, Penalty);
        break;
      }
  }
  for (auto [Map, Key] :
       {std::pair{&FileCosts, &F.Rel}, std::pair{&FunctionCosts, &Function}}) {
    UnsafetyScoreReport::Ranked &Entry = (*Map)[*Key];
    if (Entry.Name.empty()) {
      Entry.Name = *Key;
      Entry.Component = F.Component;
    }
    addTo(Entry.Penalty, Penalty);
    addTo(Entry.Unsafe, Unsafe);
  }
}

void ReportBuilder::charge(const ChargedObligation &Ch) {
  const FileInfo &F = Files[Ch.At.File];
  ScoreSection &S = F.Excluded ? Excluded : FileSections[Ch.At.File];
  std::string Function = functionOf(Ch);
  llvm::StringRef Origin = toString(Ch.Origin);

  if (Ch.Origin == ChargeOrigin::IndirectCall) {
    uint64_t W = C.Weight.IndirectBase;
    auto &Row = S.Matrix[IndirectCallRow.str()];
    if (std::optional<unsigned> Entry =
            ownersEntry(Ch, [](const UnsafetyScoreConfig::AllowlistEntry &E) {
              return E.IndirectCalls;
            })) {
      Row["allowlisted"].add({1, 0, W});
      credit(*Entry, F, 1, W);
      return;
    }
    Row["unsafe"].add({1, W, 0});
    addTo(S.Penalty, W);
    S.Origins[Origin.str()].add(1, W);
    markUnsafe(Ch, F, IndirectBit);
    rankCost(Ch, F, Function, 0, W);
    heat(Ch, F, Origin, W);
    return;
  }

  bool NotCounted = Ch.Origin == ChargeOrigin::ApiFallback && !apiIsOpen(Ch, F);
  bool HasCallee = Ch.Origin != ChargeOrigin::Body && Ch.Callee;
  auto InForce = [&](Mechanism M) { return inForce(F, M); };
  R.forEachPart(Ch, [&](const ChargePart &P) {
    uint64_t Weight = C.Weight.of(P.Category);
    addTo(S.Obligations, 1);
    auto &Row = S.Matrix[toString(P.Category).str()];
    if (NotCounted) {
      Row["not-counted"].add({1, 0, Weight});
      return;
    }
    auto [V, M] = verdict(P.By, P.Conditional, InForce);
    if (V != Verdict::Unsafe) {
      Row[(toString(V) + ":" + toString(M)).str()].add({1, 0, Weight});
      // A call's argument names the owner class apart (what it trusts is a
      // `noescape`).
      std::optional<EntityId> Owner =
          Ch.Origin == ChargeOrigin::Body ? Ch.Trusts : Ch.LifetimeTrusts;
      if (M == Mechanism::OwnerInvariant && Owner && !F.Excluded)
        creditOwner(*Owner, 1, Weight);
      if (M == Mechanism::UncheckedAnnotation && Ch.Trusts && !F.Excluded)
        creditUnchecked(*Ch.Trusts,
                        P.Category == ObligationCategory::Escape ? "noescape"
                                                                 : "nonnull",
                        1, Weight);
      if ((M == Mechanism::Configured || M == Mechanism::ConfiguredTrap) &&
          Ch.Trusts && !F.Excluded)
        creditUnchecked(*Ch.Trusts,
                        P.Category == ObligationCategory::Escape ? "allocator"
                        : M == Mechanism::Configured             ? "never_null"
                                                                 : "trapped",
                        1, Weight);
      return;
    }

    // Allowlisted: all of it, if its code is in trusted functions or its
    // callee is trusted (what the callee forwards to included); an export
    // that no call decides, if every function it comes from (its roots) is
    // trusted, however many calls forwarded it.
    auto Cover = [&](const UnsafetyScoreConfig::AllowlistEntry &E) {
      return E.Categories[static_cast<unsigned>(P.Category)];
    };
    std::optional<unsigned> Entry = ownersEntry(Ch, Cover);
    if (!Entry && HasCallee)
      for (unsigned E : entriesOf(*Ch.Callee))
        if (Cover(C.Allowlist[E])) {
          Entry = E;
          break;
        }
    if (!Entry)
      Entry = rootsEntry(Ch, P.Category, Cover);
    if (Entry) {
      Row["allowlisted"].add({1, 0, Weight});
      credit(*Entry, F, 1, Weight);
      return;
    }
    addTo(S.Unsafe, 1);
    Row["unsafe"].add({1, Weight, 0});
    addTo(S.Penalty, Weight);
    S.Origins[Origin.str()].add(1, Weight);
    markUnsafe(Ch, F, 1u << static_cast<unsigned>(P.Category));
    rankCost(Ch, F, Function, 1, Weight);
    heat(Ch, F, toString(P.Category), Weight);
  });
}

void ReportBuilder::listBoundaries(UnsafetyScoreReport &Out) {
  UnsafetyScoreReport::Boundaries &B = Out.Boundary;
  // By place and name: the specializations of a template share them.
  std::map<std::tuple<std::string, unsigned, unsigned, std::string>,
           UnsafetyScoreReport::BoundaryFunction>
      Listed;
  std::map<std::string, size_t> Matches;
  for (const AnnotationRecord &Rec : R.Annotations) {
    const FileInfo &F = Files[Rec.At.File];
    if (Rec.Annotation.Kind != AnnotationKind::Boundary || F.Excluded)
      continue;
    const std::string &Pattern = Rec.Annotation.Reason;
    ++Matches[Pattern];
    std::string Name = displayName(Rec.Function);
    UnsafetyScoreReport::BoundaryFunction &Fn =
        Listed[std::make_tuple(F.Rel, Rec.At.Line, Rec.At.Column, Name)];
    if (Fn.Name.empty()) {
      Fn.Name = std::move(Name);
      Fn.Pattern = Pattern;
      Fn.File = F.Rel;
      Fn.Line = Rec.At.Line;
      Fn.Column = Rec.At.Column;
    }
    if (auto It = BoundaryCosts.find(Rec.Function); It != BoundaryCosts.end()) {
      addTo(Fn.Unsafe, It->second.first);
      addTo(Fn.Penalty, It->second.second);
    }
  }
  B.Matched = Listed.size();
  for (auto &[Key, Fn] : Listed) {
    addTo(B.Unsafe, Fn.Unsafe);
    addTo(B.Penalty, Fn.Penalty);
    if (Fn.Unsafe || Fn.Penalty)
      B.Functions.push_back(std::move(Fn));
  }
  llvm::stable_sort(B.Functions,
                    [](const UnsafetyScoreReport::BoundaryFunction &L,
                       const UnsafetyScoreReport::BoundaryFunction &R) {
                      return L.Penalty > R.Penalty;
                    });
  // A pattern matching much of the link unit hides what its callers do
  // with what they give it.
  size_t Functions = Charged.size();
  for (const auto &[Id, Pattern] : BoundaryPatterns)
    Functions += !Charged.contains(Id);
  for (const auto &[Pattern, Count] : Matches) {
    B.Patterns.push_back(Pattern);
    if (Pattern == "*" || Count * 10 > Functions)
      warn("boundary_functions",
           "boundary_functions pattern '" + Pattern + "' matches " +
               std::to_string(Count) + " of the " + std::to_string(Functions) +
               " functions charged or matched: nothing is charged at their "
               "calls");
  }
}

void ReportBuilder::findFunctions() {
  llvm::StringMap<unsigned> ByName;
  for (const ChargedEntity &E : R.Entities) {
    if (!E.Defined || !E.File || Files[*E.File].Excluded)
      continue;
    const std::string &Component = Files[*E.File].Component;
    auto [It, Inserted] =
        ByName.try_emplace(displayName(E.Id), CountedFunctions.size());
    if (Inserted)
      CountedFunctions.push_back({Component});
    else if (Component < CountedFunctions[It->second].Component)
      CountedFunctions[It->second].Component = Component;
    FunctionOf[E.Id] = It->second;
  }
}

void ReportBuilder::countFunctions(UnsafetyScoreReport &Out) const {
  // By component, then by what each is unsafe in.
  std::map<std::string, std::map<unsigned, uint64_t>> Tallies;
  for (const CountedFunction &Fn : CountedFunctions)
    ++Tallies[Fn.Component][Fn.Unsafe];
  auto Count = [](const std::map<unsigned, uint64_t> &ByUnsafe) {
    UnsafetyScoreReport::FunctionCounts C;
    for (unsigned I = 0; I < NumObligationCategories; ++I)
      C.ByCategory[toString(static_cast<ObligationCategory>(I)).str()];
    C.ByCategory[toString(ChargeOrigin::IndirectCall).str()];
    for (const auto &[Unsafe, N] : ByUnsafe) {
      addTo(C.Scored, N);
      if (Unsafe)
        addTo(C.Unsafe, N);
      for (unsigned I = 0; I < NumObligationCategories; ++I)
        if (Unsafe & (1u << I))
          addTo(
              C.ByCategory[toString(static_cast<ObligationCategory>(I)).str()],
              N);
      if (Unsafe & IndirectBit)
        addTo(C.ByCategory[toString(ChargeOrigin::IndirectCall).str()], N);
    }
    return C;
  };
  UnsafetyScoreReport::FunctionCounts &Total = Out.Functions = Count({});
  std::map<std::string, UnsafetyScoreReport::FunctionCounts> Components;
  for (const auto &[Component, ByUnsafe] : Tallies) {
    UnsafetyScoreReport::FunctionCounts C = Count(ByUnsafe);
    Total.add(C);
    // With the parents of nested components.
    for (llvm::StringRef Name = Component;;) {
      Components[Name.str()].add(C);
      size_t Slash = Name.rfind('/');
      if (Slash == llvm::StringRef::npos)
        break;
      Name = Name.take_front(Slash);
    }
  }
  for (UnsafetyScoreReport::Component &C : Out.Components) {
    auto It = Components.find(C.Name);
    C.Functions = It != Components.end() ? std::move(It->second) : Count({});
  }
}

void ReportBuilder::heat(const ChargedObligation &Ch, const FileInfo &F,
                         llvm::StringRef Category, uint64_t Weight) {
  if (Heat && !F.Excluded)
    Heat->Lines[{F.Rel, Ch.At.Line}].add(Category, 1, Weight);
}

llvm::Expected<UnsafetyScoreReport> ReportBuilder::build(unsigned Top) {
  UnsafetyScoreReport Out;
  if (Heat)
    Heat->Root = C.Root;
  Out.Fingerprint = C.Fingerprint;
  Out.SectionTexts = C.SectionTexts;
  Out.RootAsWritten = C.RootAsWritten;
  Out.Weight = C.Weight;
  Out.OpenApi = C.Api.All                                          ? "open"
                : !C.Api.Paths.empty() || !C.Api.Functions.empty() ? "partial"
                                                                   : "closed";
  for (const UnsafetyScoreConfig::Family &Fam : C.Conditional)
    Out.InForce.push_back(toString(Fam.By).str());

  size_t Outside = 0;
  std::set<std::pair<unsigned, unsigned>> Ties;
  for (const std::string &Path : R.Files) {
    FileInfo &F = Files.emplace_back();
    F.Rel = C.relativePath(Path).str();
    Outside += !C.Root.empty() && !C.isUnderRoot(Path);
    F.Excluded = C.isExcluded(F.Rel);
    std::optional<unsigned> Tie;
    std::optional<unsigned> Comp = C.componentOf(F.Rel, &Tie);
    F.Component = Comp ? C.Components[*Comp].Name : Unassigned.str();
    if (Tie && Ties.insert({*Comp, *Tie}).second)
      warn("tie", "components '" + C.Components[*Comp].Name + "' and '" +
                      C.Components[*Tie].Name + "' match '" + F.Rel +
                      "' as specifically; it is in '" +
                      C.Components[*Comp].Name + "', declared first");
    for (auto [I, M] : llvm::enumerate(ConditionalMechanisms))
      F.InForce[I] = C.isInForce(M, F.Rel);
  }
  Out.SystemRoots = R.SystemRoots;
  for (const SystemRootSet &Set : Out.SystemRoots)
    Out.TranslationUnits += Set.TranslationUnits;
  Out.SignedOverflowDefined = R.SignedOverflowDefined;
  Out.RelaxedAliasing = R.RelaxedAliasing;
  Out.ExtractionConfigs = R.ExtractionConfigs;
  unsigned Configured = 0;
  for (const auto &[Fingerprint, Count] : R.ExtractionConfigs)
    Configured += Count;
  if (R.ExtractionConfigs.size() > 1)
    Out.Warnings.push_back(
        "the translation units were extracted with " +
        std::to_string(R.ExtractionConfigs.size()) +
        " different extraction configurations: what one trusts of the "
        "project's library, another may charge");
  if (Configured && Configured < Out.TranslationUnits)
    Out.Warnings.push_back(
        std::to_string(Out.TranslationUnits - Configured) + " of " +
        std::to_string(Out.TranslationUnits) +
        " translation units were extracted without an extraction "
        "configuration: what the others trust of the project's library, "
        "they charge");
  if (R.SystemRoots.size() > 1)
    Out.Warnings.push_back(
        "the translation units trusted " +
        std::to_string(R.SystemRoots.size()) +
        " different sets of system roots: code one trusts as system code, "
        "another may score");
  if (Outside)
    Out.Warnings.push_back(std::to_string(Outside) + " of " +
                           std::to_string(R.Files.size()) +
                           " files are not under the root '" + C.Root +
                           "'; their absolute paths are matched");

  // Patterns and expectations that name no file.
  llvm::StringSet<> RelPaths;
  for (const FileInfo &F : Files)
    RelPaths.insert(F.Rel);
  auto MatchesAFile = [&](const ScorePattern &P) {
    return llvm::any_of(Files,
                        [&](const FileInfo &F) { return P.match(F.Rel); });
  };
  for (const UnsafetyScoreConfig::Family &Fam : C.Conditional) {
    for (const ScorePattern &P : Fam.ExcludedFiles)
      if (!MatchesAFile(P))
        warn("excluded_files", "'excluded_files' pattern '" + P.text().str() +
                                   "' of " + toString(Fam.By).str() +
                                   " matches no file of the link unit");
    for (const auto &[Source, Lines] : Fam.Expectations) {
      size_t Matched = llvm::count_if(
          Lines, [&](const UnsafetyScoreConfig::ExpectedFile &E) {
            return RelPaths.contains(E.Path);
          });
      if (!Lines.empty() && !Matched) {
        if (!Lines.front().Optional)
          return llvm::createStringError(
              "no path that the expectations file '%s' lists (e.g. '%s') is "
              "a file of the link unit; is its prefix right?",
              Source.c_str(), Lines.front().Path.c_str());
        // A configuration shared by link units lists the expectations files
        // of others.
        warn("expectations", "no path that the optional expectations file '" +
                                 Source + "' lists is a file of the link unit");
        continue;
      }
      for (const UnsafetyScoreConfig::ExpectedFile &E : Lines)
        if (!RelPaths.contains(E.Path))
          warn("expectations", Source + ":" + std::to_string(E.Line) + ": '" +
                                   E.Path +
                                   "' matches no file of the link unit");
    }
  }
  for (const ScorePattern &P : C.Exclude)
    if (!MatchesAFile(P))
      warn("exclude", "'exclude' pattern '" + P.text().str() +
                          "' matches no file of the link unit");

  FileSections.resize(Files.size());
  for (const UnsafetyScoreConfig::AllowlistEntry &E : C.Allowlist) {
    UnsafetyScoreReport::AllowlistCredit &Credit = Credits.emplace_back();
    Credit.Key = E.key();
    Credit.Owner = E.Owner;
    Credit.Discharges = E.Discharges;
  }
  matchAllowlist();
  findFunctions();

  for (const AnnotationRecord &Rec : R.Annotations)
    if (Rec.Annotation.Kind == AnnotationKind::Boundary &&
        !Files[Rec.At.File].Excluded)
      BoundaryPatterns.try_emplace(Rec.Function, Rec.Annotation.Reason);
  for (const ChargedObligation &Ch : R.Charges)
    charge(Ch);
  Out.Allowlist = std::move(Credits);
  for (auto &[Key, Credit] : OwnerCredits)
    Out.OwnerInvariants.push_back(std::move(Credit));
  llvm::stable_sort(Out.OwnerInvariants,
                    [](const UnsafetyScoreReport::OwnerInvariantCredit &L,
                       const UnsafetyScoreReport::OwnerInvariantCredit &R) {
                      return L.Penalty > R.Penalty;
                    });
  listAnnotations(Out);
  listBoundaries(Out);

  // Components, with the parents of nested ones.
  std::map<std::string, ScoreSection> Components;
  auto AddWithParents = [&](llvm::StringRef Name, const ScoreSection *S) {
    while (true) {
      ScoreSection &Into = Components[Name.str()];
      if (S)
        Into.add(*S);
      size_t Slash = Name.rfind('/');
      if (Slash == llvm::StringRef::npos)
        return;
      Name = Name.take_front(Slash);
    }
  };
  for (const UnsafetyScoreConfig::Component &Comp : C.Components)
    AddWithParents(Comp.Name, nullptr);
  for (auto [F, S] : llvm::zip_equal(Files, FileSections)) {
    if (F.Excluded)
      continue;
    Out.Total.add(S);
    if (S.Obligations || S.indirectCalls())
      AddWithParents(F.Component, &S);
  }
  Out.Excluded = {Excluded.Unsafe, Excluded.Penalty};
  if (uint64_t Calls =
          Excluded.Matrix[IndirectCallRow.str()]["unsafe"].Obligations)
    addTo(Out.Excluded.Obligations, Calls);
  for (auto &[Name, S] : Components)
    Out.Components.push_back({Name, std::move(S), {}});
  countFunctions(Out);

  auto Ranking = [Top](std::map<std::string, UnsafetyScoreReport::Ranked> &M) {
    std::vector<UnsafetyScoreReport::Ranked> V;
    for (auto &[Name, Entry] : M)
      V.push_back(std::move(Entry));
    llvm::stable_sort(V, [](const UnsafetyScoreReport::Ranked &L,
                            const UnsafetyScoreReport::Ranked &R) {
      return L.Penalty > R.Penalty;
    });
    if (Top && V.size() > Top)
      V.resize(Top);
    return V;
  };
  Out.TopFiles = Ranking(FileCosts);
  Out.TopFunctions = Ranking(FunctionCosts);

  constexpr uint64_t Max = std::numeric_limits<uint64_t>::max();
  if (Out.Total.Penalty == Max || Out.Excluded.Penalty == Max ||
      llvm::any_of(Out.Allowlist,
                   [](const UnsafetyScoreReport::AllowlistCredit &A) {
                     return A.Penalty == Max;
                   }) ||
      llvm::any_of(Out.OwnerInvariants,
                   [](const UnsafetyScoreReport::OwnerInvariantCredit &O) {
                     return O.Penalty == Max;
                   }))
    Out.Warnings.push_back("amounts saturated at 2^64-1 millipoints; the "
                           "weights are too large");
  for (auto &[Kind, Count] : WarningCounts)
    if (Count > MaxWarnings)
      Warnings.push_back("and " + std::to_string(Count - MaxWarnings) +
                         " more warnings like these (" + Kind + ")");
  llvm::append_range(Out.Warnings, Warnings);
  return Out;
}

} // namespace

llvm::Expected<UnsafetyScoreReport>
ssaf::computeUnsafetyScoreReport(const UnsafetyScoreResult &Result,
                                 const UnsafetyScoreConfig &Config,
                                 unsigned Top, UnsafetyScoreHeatMap *HeatMap,
                                 llvm::ArrayRef<std::string> Names) {
  return ReportBuilder(Result, Config, HeatMap, Names).build(Top);
}

//===----------------------------------------------------------------------===//
// JSON
//===----------------------------------------------------------------------===//

using llvm::json::Array;
using llvm::json::Object;
using llvm::json::Value;

/// The version of the JSON report, which a baseline must have.
constexpr int64_t ReportVersion = 4;

static Value amount(uint64_t N) { return std::to_string(N); }

static Value signedAmount(int64_t N) {
  return (N > 0 ? "+" : "") + std::to_string(N);
}

/// \returns \p N of \p Of in hundredths of a percent, rounded.
static uint64_t shareOf(uint64_t N, uint64_t Of) {
  return Of ? (N * 20000 + Of) / (2 * Of) : 0;
}

/// \returns the share \p N of \p Of as a percentage with two decimals.
static std::string percentOf(uint64_t N, uint64_t Of) {
  uint64_t Share = shareOf(N, Of);
  return (llvm::Twine(Share / 100) + "." + (Share % 100 < 10 ? "0" : "") +
          llvm::Twine(Share % 100))
      .str();
}

static Object functionsToJSON(const UnsafetyScoreReport::FunctionCounts &C) {
  Object Categories;
  for (const auto &[K, N] : C.ByCategory)
    Categories[K] =
        Object{{"unsafe", amount(N)}, {"percent", percentOf(N, C.Scored)}};
  return Object{{"scored", amount(C.Scored)},
                {"unsafe", amount(C.Unsafe)},
                {"unsafe_percent", percentOf(C.Unsafe, C.Scored)},
                {"safe", amount(C.Scored - C.Unsafe)},
                {"safe_percent", percentOf(C.Scored - C.Unsafe, C.Scored)},
                {"categories", std::move(Categories)}};
}

static Object tallyToJSON(const ScoreTally &T) {
  return Object{{"obligations", amount(T.Obligations)},
                {"penalty", amount(T.Penalty)}};
}

static Object sectionToJSON(const ScoreSection &S) {
  Object Matrix;
  for (const auto &[Category, Row] : S.Matrix) {
    Object Cells;
    for (const auto &[Outcome, Cell] : Row)
      Cells[Outcome] = Object{{"obligations", amount(Cell.Obligations)},
                              {"penalty", amount(Cell.Penalty)},
                              {"credit", amount(Cell.Credit)}};
    Matrix[Category] = std::move(Cells);
  }
  Object Origins;
  for (const auto &[K, T] : S.Origins)
    Origins[K] = tallyToJSON(T);
  return Object{{"penalty", amount(S.Penalty)},
                {"obligations", amount(S.Obligations)},
                {"unsafe", amount(S.Unsafe)},
                {"matrix", std::move(Matrix)},
                {"origins", std::move(Origins)}};
}

static Array rankedToJSON(const std::vector<UnsafetyScoreReport::Ranked> &V,
                          llvm::StringRef Key) {
  Array A;
  for (const UnsafetyScoreReport::Ranked &R : V)
    A.push_back(Object{{Key, R.Name},
                       {"component", R.Component},
                       {"penalty", amount(R.Penalty)},
                       {"unsafe", amount(R.Unsafe)}});
  return A;
}

static Object weightsToJSON(const UnsafetyScoreConfig::Weights &W) {
  Object Categories;
  for (unsigned I = 0; I < NumObligationCategories; ++I)
    Categories[toString(static_cast<ObligationCategory>(I))] =
        amount(W.Category[I]);
  return Object{{"categories", std::move(Categories)},
                {"indirect_call", Object{{"base", amount(W.IndirectBase)}}}};
}

static uint64_t allowlistCredit(const UnsafetyScoreReport &R) {
  uint64_t Total = 0;
  for (const UnsafetyScoreReport::AllowlistCredit &A : R.Allowlist)
    addTo(Total, A.Penalty);
  return Total;
}

static Array rootSetsToJSON(const std::vector<SystemRootSet> &V) {
  Array A;
  for (const SystemRootSet &Set : V) {
    Array Roots;
    for (const SystemRoot &Root : Set.Roots)
      Roots.push_back(
          Object{{"path", Root.Path}, {"kind", toString(Root.Kind)}});
    A.push_back(Object{{"translation_units", Set.TranslationUnits},
                       {"roots", std::move(Roots)}});
  }
  return A;
}

llvm::json::Value ssaf::toJSON(const UnsafetyScoreReport &R) {
  Object Sections;
  for (const auto &[K, V] : R.SectionTexts)
    Sections[K] = V;
  Object Config{{"fingerprint", R.Fingerprint},
                {"sections", std::move(Sections)},
                {"root", R.RootAsWritten},
                {"weights", weightsToJSON(R.Weight)},
                {"conditional_in_force", Array(R.InForce)},
                {"open_api", R.OpenApi == "open"},
                {"open_api_scope", R.OpenApi}};

  Array Components;
  for (const UnsafetyScoreReport::Component &C : R.Components)
    Components.push_back(Object{{"name", C.Name},
                                {"total", sectionToJSON(C.Total)},
                                {"functions", functionsToJSON(C.Functions)}});

  Array Allowlist;
  for (const UnsafetyScoreReport::AllowlistCredit &A : R.Allowlist)
    Allowlist.push_back(Object{{"key", A.Key},
                               {"owner", A.Owner},
                               {"discharges", Array(A.Discharges)},
                               {"matched", A.Entities != 0},
                               {"entities", amount(A.Entities)},
                               {"files", amount(A.Files)},
                               {"examples", Array(A.Examples)},
                               {"obligations", amount(A.Obligations)},
                               {"penalty", amount(A.Penalty)}});

  Array Owners;
  uint64_t OwnerCredit = 0;
  for (const UnsafetyScoreReport::OwnerInvariantCredit &O : R.OwnerInvariants) {
    addTo(OwnerCredit, O.Penalty);
    Owners.push_back(Object{{"name", O.Name},
                            {"file", O.File},
                            {"line", O.Line},
                            {"column", O.Column},
                            {"obligations", amount(O.Obligations)},
                            {"credit", amount(O.Penalty)}});
  }

  Array Trusted, Untrusted;
  uint64_t UncheckedCredit = 0;
  for (const UnsafetyScoreReport::Annotation &A : R.Annotations) {
    Object Obj{{"kind", A.Kind}, {"name", A.Name},     {"file", A.File},
               {"line", A.Line}, {"column", A.Column}, {"check", A.Check}};
    if (A.Param)
      Obj["param"] = *A.Param;
    if (!A.ParamName.empty())
      Obj["param_name"] = A.ParamName;
    if (uncheckedLabel(A.Check)) {
      addTo(UncheckedCredit, A.Credit);
      Obj["obligations"] = amount(A.Obligations);
      Obj["credit"] = amount(A.Credit);
    }
    Trusted.push_back(std::move(Obj));
  }
  for (const auto &[Key, Count] : R.Untrusted)
    Untrusted.push_back(Object{
        {"kind", Key.first}, {"check", Key.second}, {"count", amount(Count)}});

  const UnsafetyScoreReport::Boundaries &B = R.Boundary;
  Array BoundaryFunctions;
  for (const UnsafetyScoreReport::BoundaryFunction &Fn : B.Functions)
    BoundaryFunctions.push_back(Object{{"name", Fn.Name},
                                       {"pattern", Fn.Pattern},
                                       {"file", Fn.File},
                                       {"line", Fn.Line},
                                       {"column", Fn.Column},
                                       {"obligations", amount(Fn.Unsafe)},
                                       {"penalty", amount(Fn.Penalty)}});

  Object Root{
      {"version", ReportVersion},
      {"analysis_version", UnsafetyScoreAnalysisVersion},
      {"link_unit", R.LinkUnit},
      {"config", std::move(Config)},
      {"total", sectionToJSON(R.Total)},
      {"excluded", tallyToJSON(R.Excluded)},
      {"credits", Object{{"allowlist", amount(allowlistCredit(R))},
                         {"not_counted", amount(R.Total.credit("not-counted"))},
                         {"conditional", amount(conditionalCredit(R.Total))},
                         {"owner_invariant", amount(OwnerCredit)},
                         {"unchecked_annotation", amount(UncheckedCredit)}}},
      {"functions", functionsToJSON(R.Functions)},
      {"components", std::move(Components)},
      {"top_files", rankedToJSON(R.TopFiles, "file")},
      {"top_functions", rankedToJSON(R.TopFunctions, "function")},
      {"allowlist", std::move(Allowlist)},
      {"owner_invariants", std::move(Owners)},
      {"annotations", Object{{"trusted", std::move(Trusted)},
                             {"untrusted", std::move(Untrusted)}}},
      {"boundaries", Object{{"matched", B.Matched},
                            {"patterns", Array(B.Patterns)},
                            {"obligations", amount(B.Unsafe)},
                            {"penalty", amount(B.Penalty)},
                            {"functions", std::move(BoundaryFunctions)}}},
      {"translation_units", R.TranslationUnits},
      {"system_roots", rootSetsToJSON(R.SystemRoots)},
      {"warnings", Array(R.Warnings)}};
  if (R.SignedOverflowDefined)
    Root["wrapv_translation_units"] = R.SignedOverflowDefined;
  if (R.RelaxedAliasing)
    Root["no_strict_aliasing_translation_units"] = R.RelaxedAliasing;
  if (!R.ExtractionConfigs.empty()) {
    Object Counts;
    for (const auto &[Fingerprint, Count] : R.ExtractionConfigs)
      Counts[Fingerprint] = Count;
    Root["extraction_configs"] = std::move(Counts);
  }

  if (const std::optional<UnsafetyScoreReport::Delta> &D = R.Compared) {
    auto ChangeToJSON = [](const UnsafetyScoreReport::Change &C) {
      return Object{{"before", amount(C.Before)},
                    {"after", amount(C.After)},
                    {"change", signedAmount(C.delta())}};
    };
    auto Changes =
        [&](const std::map<std::string, UnsafetyScoreReport::Change> &M) {
          Object Obj;
          for (const auto &[K, C] : M)
            Obj[K] = ChangeToJSON(C);
          return Obj;
        };
    Root["delta"] =
        Object{{"baseline_fingerprint", D->BaselineFingerprint},
               {"baseline_link_unit", D->BaselineLinkUnit},
               {"config_changed", D->ConfigChanged},
               {"changed_sections", Array(D->ChangedSections)},
               {"analysis_changed", D->BaselineAnalysisVersion.has_value()},
               {"extraction_config_changed", D->ExtractionConfigChanged},
               {"penalty", ChangeToJSON(D->Penalty)},
               {"excluded_penalty", ChangeToJSON(D->ExcludedPenalty)},
               {"allowlist_credit", ChangeToJSON(D->AllowlistCredit)},
               {"components", Changes(D->Components)},
               {"categories", Changes(D->Categories)}};
  }
  return Root;
}

//===----------------------------------------------------------------------===//
// Delta
//===----------------------------------------------------------------------===//

/// Reads the amount at \p Key of \p Obj.
static llvm::Expected<uint64_t> readAmount(const Object *Obj,
                                           llvm::StringRef Key) {
  uint64_t N = 0;
  std::optional<llvm::StringRef> S = Obj ? Obj->getString(Key) : std::nullopt;
  if (S && !S->getAsInteger(10, N))
    return N;
  return llvm::createStringError("baseline report: expected an amount at '%s'",
                                 Key.str().c_str());
}

llvm::Error ssaf::compareWithBaseline(UnsafetyScoreReport &R,
                                      const llvm::json::Value &Baseline) {
  const Object *Root = Baseline.getAsObject();
  if (!Root || Root->getInteger("version") != ReportVersion)
    return llvm::createStringError(
        "baseline report: expected a report of version %d",
        static_cast<int>(ReportVersion));
  const Object *Config = Root->getObject("config");
  const Object *Total = Root->getObject("total");
  const Object *Credits = Root->getObject("credits");
  const Array *Components = Root->getArray("components");
  std::optional<int64_t> AnalysisVersion = Root->getInteger("analysis_version");
  if (!Config || !Total || !Credits || !Components || !AnalysisVersion ||
      *AnalysisVersion < 0)
    return llvm::createStringError("baseline report: missing sections");

  UnsafetyScoreReport::Delta D;
  D.BaselineLinkUnit = Root->getString("link_unit").value_or("").str();
  if (D.BaselineLinkUnit != R.LinkUnit)
    R.Warnings.push_back("the baseline is a report of link unit '" +
                         D.BaselineLinkUnit + "', not '" + R.LinkUnit + "'");
  D.BaselineFingerprint = Config->getString("fingerprint").value_or("").str();
  D.ConfigChanged = D.BaselineFingerprint != R.Fingerprint;
  const Object *Sections = Config->getObject("sections");
  for (const auto &[K, V] : R.SectionTexts)
    if (!Sections || Sections->getString(K) != llvm::StringRef(V))
      D.ChangedSections.push_back(K);
  {
    // The configurations used, and whether some translation units used
    // none, whatever the number of translation units of each.
    auto Used = [](const std::map<std::string, unsigned> &Configs,
                   uint64_t TranslationUnits) {
      std::set<std::string> Names;
      uint64_t Configured = 0;
      for (const auto &[Name, Count] : Configs) {
        Names.insert(Name);
        Configured += Count;
      }
      return std::pair(Names, Configured < TranslationUnits);
    };
    std::map<std::string, unsigned> Configs;
    if (const Object *C = Root->getObject("extraction_configs"))
      for (const auto &[Name, Count] : *C)
        Configs[Name.str()] = Count.getAsUINT64().value_or(0);
    D.ExtractionConfigChanged =
        Used(Configs, Root->getInteger("translation_units").value_or(0)) !=
        Used(R.ExtractionConfigs, R.TranslationUnits);
  }
  if (*AnalysisVersion != UnsafetyScoreAnalysisVersion) {
    D.BaselineAnalysisVersion = static_cast<unsigned>(*AnalysisVersion);
    R.Warnings.push_back("the baseline is a report of version " +
                         std::to_string(*AnalysisVersion) +
                         " of the analysis, not " +
                         std::to_string(UnsafetyScoreAnalysisVersion) +
                         ": the change is the analysis' as well as the code's");
  }

  for (auto [Change, Obj, Key, After] :
       {std::tuple{&D.Penalty, Total, "penalty", R.Total.Penalty},
        std::tuple{&D.ExcludedPenalty, Root->getObject("excluded"), "penalty",
                   R.Excluded.Penalty},
        std::tuple{&D.AllowlistCredit, Credits, "allowlist",
                   allowlistCredit(R)}}) {
    llvm::Expected<uint64_t> Before = readAmount(Obj, Key);
    if (!Before)
      return Before.takeError();
    *Change = {*Before, After};
  }

  for (const Value &V : *Components) {
    const Object *C = V.getAsObject();
    std::optional<llvm::StringRef> Name =
        C ? C->getString("name") : std::nullopt;
    if (!Name)
      return llvm::createStringError("baseline report: unnamed component");
    llvm::Expected<uint64_t> P = readAmount(C->getObject("total"), "penalty");
    if (!P)
      return P.takeError();
    D.Components[Name->str()].Before = *P;
  }
  for (const UnsafetyScoreReport::Component &C : R.Components)
    D.Components[C.Name].After = C.Total.Penalty;

  // The penalty of each category is that of its unsafe cell.
  if (const Object *Matrix = Total->getObject("matrix"))
    for (const auto &[K, Row] : *Matrix) {
      uint64_t &Before = D.Categories[K.str()].Before;
      if (const Object *Cells = Row.getAsObject())
        if (const Object *Unsafe = Cells->getObject("unsafe")) {
          llvm::Expected<uint64_t> P = readAmount(Unsafe, "penalty");
          if (!P)
            return P.takeError();
          Before = *P;
        }
    }
  for (const auto &[K, Row] : R.Total.Matrix)
    D.Categories[K];
  for (const auto &[K, T] : R.Total.byCategory())
    D.Categories[K].After = T.Penalty;

  R.Compared = std::move(D);
  return llvm::Error::success();
}

//===----------------------------------------------------------------------===//
// Text
//===----------------------------------------------------------------------===//

namespace {

/// A change of millipoints, as points with its sign.
struct SignedPoints {
  int64_t Millipoints;
  friend llvm::raw_ostream &operator<<(llvm::raw_ostream &OS, SignedPoints P) {
    uint64_t Magnitude = P.Millipoints < 0
                             ? uint64_t(0) - uint64_t(P.Millipoints)
                             : uint64_t(P.Millipoints);
    return OS << (P.Millipoints < 0 ? "-" : "+") << Points{Magnitude};
  }
};

void printTally(llvm::raw_ostream &OS, llvm::StringRef Indent,
                llvm::StringRef Name, uint64_t Obligations, uint64_t Penalty,
                llvm::StringRef Unit = "obligations") {
  std::string P;
  llvm::raw_string_ostream PS(P);
  PS << Points{Penalty};
  OS << Indent << llvm::left_justify(Name, 40) << " "
     << llvm::right_justify(P, 12) << "  (" << Obligations << " " << Unit
     << ")\n";
}

void printSection(llvm::raw_ostream &OS, const ScoreSection &S,
                  llvm::StringRef Indent) {
  OS << Indent << "penalty " << Points{S.Penalty} << " points: " << S.Unsafe
     << " of " << S.Obligations << " obligations cost, " << S.indirectCalls()
     << " indirect calls\n";
  std::string Deeper = (Indent + "  ").str();
  std::string Deepest = (Indent + "    ").str();
  if (!S.Matrix.empty()) {
    OS << Indent << "by category (penalty, and obligations by outcome):\n";
    std::map<std::string, ScoreTally> Costs = S.byCategory();
    for (const auto &[Category, Row] : S.Matrix) {
      const ScoreTally &Cost = Costs[Category];
      printTally(OS, Deeper, Category, Cost.Obligations, Cost.Penalty,
                 "unsafe");
      for (const auto &[Outcome, Cell] : Row) {
        OS << Deepest << llvm::left_justify(Outcome, 30) << " "
           << llvm::right_justify(std::to_string(Cell.Obligations), 10);
        if (Cell.Credit)
          OS << "  credit " << Points{Cell.Credit};
        OS << "\n";
      }
    }
  }
  if (!S.Origins.empty()) {
    OS << Indent << "by origin:\n";
    for (const auto &[K, T] : S.Origins)
      printTally(OS, Deeper, K, T.Obligations, T.Penalty);
  }
}

/// \returns the share \p N of \p Of as "P%".
std::string percent(uint64_t N, uint64_t Of) { return percentOf(N, Of) + "%"; }

/// \returns where \p File, \p Line, \p Column is.
std::string place(llvm::StringRef File, unsigned Line, unsigned Column) {
  if (File.empty())
    return "(unknown)";
  return llvm::formatv("{0}:{1}:{2}", File, Line, Column);
}

void printFunctions(llvm::raw_ostream &OS,
                    const UnsafetyScoreReport::FunctionCounts &C) {
  OS << "  " << C.Scored << " scored: " << C.Unsafe << " unsafe ("
     << percent(C.Unsafe, C.Scored) << "), " << C.Scored - C.Unsafe
     << " fully safe (" << percent(C.Scored - C.Unsafe, C.Scored) << ")\n";
  OS << "  unsafe by category:\n";
  for (const auto &[Category, N] : C.ByCategory)
    if (N)
      OS << "    " << llvm::left_justify(Category, 30) << " "
         << llvm::right_justify(std::to_string(N), 10) << "  ("
         << percent(N, C.Scored) << ")\n";
}

} // namespace

void ssaf::printText(llvm::raw_ostream &OS, const UnsafetyScoreReport &R) {
  OS << "Unsafety score: " << Points{R.Total.Penalty} << " points\n";
  OS << "  configuration " << llvm::StringRef(R.Fingerprint).take_front(16)
     << ", conditional mechanisms in force: "
     << (R.InForce.empty() ? std::string("none") : llvm::join(R.InForce, ", "))
     << ", exported API: " << R.OpenApi << "\n";
  OS << "  translation units: " << R.TranslationUnits << "\n";
  for (const SystemRootSet &Set : R.SystemRoots) {
    OS << "  system roots (" << Set.TranslationUnits << " translation unit"
       << (Set.TranslationUnits == 1 ? "" : "s") << "): ";
    if (Set.Roots.empty())
      OS << "none";
    llvm::ListSeparator LS;
    for (const SystemRoot &Root : Set.Roots)
      OS << LS << Root.Path << " (" << toString(Root.Kind) << ")";
    OS << "\n";
  }
  if (R.SignedOverflowDefined)
    OS << "  -fwrapv: signed overflow is defined in " << R.SignedOverflowDefined
       << " of " << R.TranslationUnits
       << " translation units (wrapping arithmetic is not charged)\n";
  if (R.RelaxedAliasing)
    OS << "  -fno-strict-aliasing: the aliasing rules are dropped in "
       << R.RelaxedAliasing << " of " << R.TranslationUnits
       << " translation units (pointer casts between integer types of the "
          "same representation are not charged)\n";
  for (const auto &[Fingerprint, Count] : R.ExtractionConfigs)
    OS << "  extraction configuration " << Fingerprint << " (" << Count
       << " of " << R.TranslationUnits << " translation units)\n";
  for (const std::string &W : R.Warnings)
    OS << "warning: " << W << "\n";
  OS << "\nTotal\n";
  printSection(OS, R.Total, "  ");
  OS << "\nFunctions (unsafe: charged something that costs)\n";
  printFunctions(OS, R.Functions);

  if (!R.Components.empty()) {
    OS << "\nComponents\n";
    for (const UnsafetyScoreReport::Component &C : R.Components) {
      size_t Depth = llvm::count(C.Name, '/');
      std::string Indent(2 + 2 * Depth, ' ');
      printTally(OS, Indent, C.Name, C.Total.Unsafe, C.Total.Penalty, "unsafe");
      OS << Indent << "  functions: " << C.Functions.Unsafe << " of "
         << C.Functions.Scored << " unsafe ("
         << percent(C.Functions.Unsafe, C.Functions.Scored) << ")\n";
    }
  }
  auto Ranking = [&](llvm::StringRef Title,
                     const std::vector<UnsafetyScoreReport::Ranked> &V) {
    if (V.empty())
      return;
    OS << "\n" << Title << "\n";
    for (const UnsafetyScoreReport::Ranked &E : V)
      printTally(OS, "  ", E.Name + " [" + E.Component + "]", E.Unsafe,
                 E.Penalty, "unsafe");
  };
  Ranking("Top files", R.TopFiles);
  Ranking("Top functions", R.TopFunctions);

  if (!R.Allowlist.empty()) {
    OS << "\nAllowlist\n";
    for (const UnsafetyScoreReport::AllowlistCredit &A : R.Allowlist) {
      printTally(OS, "  ", A.Key + " [" + A.Owner + "]", A.Obligations,
                 A.Penalty, "discharged");
      OS << "    matches " << A.Entities << " entities in " << A.Files
         << " files";
      if (!A.Examples.empty())
        OS << ": " << llvm::join(A.Examples, ", ")
           << (A.Examples.size() == MaxExamples && A.Entities > MaxExamples
                   ? ", ..."
                   : "");
      OS << "\n";
    }
  }

  if (!R.OwnerInvariants.empty()) {
    OS << "\nOwner invariants (trusted)\n";
    for (const UnsafetyScoreReport::OwnerInvariantCredit &O :
         R.OwnerInvariants) {
      printTally(OS, "  ", O.Name, O.Obligations, O.Penalty, "discharged");
      OS << "    defined at " << place(O.File, O.Line, O.Column) << "\n";
    }
  }

  if (!R.Annotations.empty())
    OS << "\nTrusted annotations\n";
  for (const UnsafetyScoreReport::Annotation &A : R.Annotations) {
    OS << "  " << A.Kind << " " << A.Name;
    if (A.Param)
      OS << " param " << *A.Param;
    if (!A.ParamName.empty())
      OS << " (" << A.ParamName << ")";
    OS << " at " << place(A.File, A.Line, A.Column) << ": ";
    if (std::optional<llvm::StringRef> Label = uncheckedLabel(A.Check))
      OS << *Label << ", " << Points{A.Credit} << " points (" << A.Obligations
         << (A.Obligations == 1 ? " obligation)" : " obligations)");
    else
      OS << A.Check;
    OS << "\n";
  }
  if (!R.Untrusted.empty()) {
    OS << "\nUntrusted annotations (credit withdrawn)\n";
    for (const auto &[Key, Count] : R.Untrusted)
      OS << "  " << Key.first << " (" << Key.second << "): " << Count << "\n";
  }

  if (const UnsafetyScoreReport::Boundaries &B = R.Boundary; B.Matched) {
    OS << "\nBoundary functions (extraction configuration: charged in their "
          "bodies, not at their calls)\n";
    OS << "  " << B.Matched << " matched (patterns "
       << llvm::join(llvm::map_range(
                         B.Patterns,
                         [](const std::string &P) { return "'" + P + "'"; }),
                     ", ")
       << "), " << Points{B.Penalty} << " points charged in them (" << B.Unsafe
       << " unsafe)\n";
    for (const UnsafetyScoreReport::BoundaryFunction &Fn : B.Functions)
      OS << "  " << Fn.Name << " at " << place(Fn.File, Fn.Line, Fn.Column)
         << " ('" << Fn.Pattern << "'): " << Points{Fn.Penalty} << " points ("
         << Fn.Unsafe << " unsafe)\n";
  }

  OS << "\nExcluded: " << Points{R.Excluded.Penalty} << " points ("
     << R.Excluded.Obligations << " unsafe)\n";

  if (const std::optional<UnsafetyScoreReport::Delta> &D = R.Compared) {
    OS << "\nChange from the baseline: " << SignedPoints{D->Penalty.delta()}
       << " points (" << Points{D->Penalty.Before} << " -> "
       << Points{D->Penalty.After} << ")\n";
    if (D->ConfigChanged)
      OS << "  the configuration changed: "
         << (D->ChangedSections.empty()
                 ? std::string("(formatting or allowlist metadata)")
                 : llvm::join(D->ChangedSections, ", "))
         << "\n";
    if (D->BaselineAnalysisVersion)
      OS << "  the analysis changed (version " << *D->BaselineAnalysisVersion
         << " -> " << UnsafetyScoreAnalysisVersion << ")\n";
    if (D->ExtractionConfigChanged)
      OS << "  the extraction configuration changed\n";
    OS << "  excluded penalty: " << SignedPoints{D->ExcludedPenalty.delta()}
       << "\n";
    OS << "  allowlist credit: " << SignedPoints{D->AllowlistCredit.delta()}
       << "\n";
    for (auto [Title, Changes] : {std::pair{"components", &D->Components},
                                  std::pair{"categories", &D->Categories}}) {
      bool Any = false;
      for (const auto &[K, C] : *Changes) {
        if (!C.delta())
          continue;
        if (!Any)
          OS << "  " << Title << ":\n";
        Any = true;
        OS << "    " << llvm::left_justify(K, 30) << " "
           << SignedPoints{C.delta()} << "\n";
      }
    }
  }
}
