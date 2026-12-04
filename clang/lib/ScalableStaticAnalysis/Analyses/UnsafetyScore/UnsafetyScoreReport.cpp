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
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScoreHeatMap.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/Support/Format.h"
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

/// \returns how text reports say the check \p Check of an annotation trusted
/// unchecked, if it is one.
static std::optional<llvm::StringRef> uncheckedLabel(llvm::StringRef Check) {
  if (Check == OutsideLinkUnit)
    return "unchecked (outside the link unit)";
  if (Check == CalleeUnknown)
    return "unchecked (callee unknown)";
  return std::nullopt;
}

//===----------------------------------------------------------------------===//
// Tallies
//===----------------------------------------------------------------------===//

static void addTo(uint64_t &Into, uint64_t N) {
  Into = llvm::SaturatingAdd(Into, N);
}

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
  addTo(Suppressed, O.Suppressed);
  for (const auto &[Category, Row] : O.Matrix)
    for (const auto &[Outcome, Cell] : Row)
      Matrix[Category][Outcome].add(Cell);
  for (const auto &[K, T] : O.Suppressions)
    Suppressions[K].add(T);
  for (const auto &[K, T] : O.Counterfactuals)
    Counterfactuals[K].add(T);
  for (const auto &[K, T] : O.Origins)
    Origins[K].add(T);
  addTo(Indirect.Calls, O.Indirect.Calls);
  addTo(Indirect.Penalty, O.Indirect.Penalty);
  addTo(Indirect.Allowlisted, O.Indirect.Allowlisted);
}

std::map<std::string, ScoreTally> ScoreSection::byCategory() const {
  std::map<std::string, ScoreTally> Out;
  // By outcome rather than penalty: a weight may be 0.
  for (const auto &[Category, Row] : Matrix)
    for (const auto &[Outcome, Cell] : Row)
      if (Outcome == "unsafe" ||
          llvm::StringRef(Outcome).starts_with("suppressed:"))
        Out[Category].add(Cell.Obligations, Cell.Penalty);
  return Out;
}

uint64_t ScoreSection::credit(llvm::StringRef OutcomePrefix) const {
  uint64_t Total = 0;
  for (const auto &[Category, Row] : Matrix)
    for (const auto &[Outcome, Cell] : Row)
      if (llvm::StringRef(Outcome).starts_with(OutcomePrefix))
        addTo(Total, Cell.Credit);
  return Total;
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

unsigned rank(Verdict V) {
  switch (V) {
  case Verdict::Unsafe:
  case Verdict::Exported:
    return 0;
  case Verdict::Suppressed:
    return 1;
  case Verdict::Trapped:
  case Verdict::Discharged:
    return 2;
  }
  llvm_unreachable("unknown Verdict");
}

class ReportBuilder {
public:
  ReportBuilder(const UnsafetyScoreResult &R, const UnsafetyScoreConfig &C,
                UnsafetyScoreHeatMap *Heat)
      : R(R), C(C), Heat(Heat) {}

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
    if (By != Mechanism::None) {
      Verdict V = getVerdict(By);
      return {V == Verdict::Exported ? Verdict::Unsafe : V, By};
    }
    std::pair<Verdict, Mechanism> Best = {Verdict::Unsafe, Mechanism::None};
    for (const ConditionalVerdict &CV : Conditional)
      if (InForce(CV.By) && rank(CV.getVerdict()) > rank(Best.first))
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
    if (!E || E->Name.empty())
      return "(unnamed)";
    if (E->Internal && E->File)
      return E->Name + " (" + Files[*E->File].Rel + ")";
    return E->Name;
  }

  void matchAllowlist();

  /// Lists the annotations of the result outside excluded files, the owner
  /// classes \p Out credits and the annotations outside the link unit
  /// credited (UncheckedCredits), into \p Out.
  void listAnnotations(UnsafetyScoreReport &Out) const {
    // By place, kind, name and parameter: the specializations of a template
    // share them, merged as copies are (mergeAnnotationCheck).
    std::map<std::tuple<std::string, unsigned, unsigned, std::string,
                        std::string, std::optional<unsigned>>,
             std::pair<UnsafetyScoreReport::Annotation, AnnotationCheck>>
        Listed;
    auto List = [&](UnsafetyScoreReport::Annotation A, AnnotationCheck C) {
      auto Key =
          std::make_tuple(A.File, A.Line, A.Column, A.Kind, A.Name, A.Param);
      auto [It, Inserted] = Listed.try_emplace(Key, A, C);
      if (Inserted)
        return;
      // Credits add up.
      uint64_t Obligations = A.Obligations, Credit = A.Credit;
      AnnotationCheck Merged = mergeAnnotationCheck(It->second.second, C);
      if (Merged != It->second.second) {
        A.Obligations = It->second.first.Obligations;
        A.Credit = It->second.first.Credit;
        It->second = {std::move(A), Merged};
      }
      addTo(It->second.first.Obligations, Obligations);
      addTo(It->second.first.Credit, Credit);
    };
    // The `lifetimebound` annotations of a function are listed together, at
    // the first, trusted if all of them are, with what they discharge.
    std::map<EntityId,
             std::pair<UnsafetyScoreReport::Annotation, AnnotationCheck>>
        LifetimeBound;
    for (const AnnotationRecord &Rec : R.Annotations) {
      const CheckedAnnotation &CA = Rec.Annotation;
      const FileInfo &F = Files[CA.At.File];
      if (F.Excluded)
        continue;
      if (CA.Kind == AnnotationKind::LifetimeBound) {
        auto [It, Inserted] = LifetimeBound.try_emplace(Rec.Function);
        auto &[A, Check] = It->second;
        if (Inserted) {
          A.Kind = toString(CA.Kind).str();
          A.Name = displayName(Rec.Function);
          A.File = F.Rel;
          A.Line = CA.At.Line;
          A.Column = CA.At.Column;
          Check = CA.Check;
          if (auto C = LifetimeBoundCredits.find(Rec.Function);
              C != LifetimeBoundCredits.end())
            std::tie(A.Obligations, A.Credit) = C->second;
        }
        Check = std::max(Check, CA.Check);
        continue;
      }
      UnsafetyScoreReport::Annotation A;
      A.Kind = toString(CA.Kind).str();
      A.Name = displayName(Rec.Function);
      A.Param = CA.Param;
      A.File = F.Rel;
      A.Line = CA.At.Line;
      A.Column = CA.At.Column;
      A.Trusted = CA.Check == AnnotationCheck::Checked;
      A.Check = toString(CA.Check).str();
      List(std::move(A), CA.Check);
    }
    for (const UnsafetyScoreReport::OwnerInvariantCredit &O :
         Out.OwnerInvariants) {
      UnsafetyScoreReport::Annotation A;
      A.Kind = "owner";
      A.Name = O.Name;
      A.File = O.File;
      A.Line = O.Line;
      A.Column = O.Column;
      A.Trusted = true;
      A.Check = "unchecked";
      List(std::move(A), AnnotationCheck::Checked);
    }
    for (auto &[Id, Entry] : LifetimeBound) {
      auto &[A, Check] = Entry;
      A.Trusted = Check == AnnotationCheck::Checked;
      A.Check = toString(Check).str();
      if (!A.Trusted)
        A.Obligations = A.Credit = 0;
      List(A, Check);
    }
    for (const auto &[Key, A] : UncheckedCredits)
      List(A, AnnotationCheck::Checked);
    for (bool Trusted : {true, false})
      for (auto &[Key, A] : Listed)
        if (A.first.Trusted == Trusted)
          Out.Annotations.push_back(A.first);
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

  /// \returns whether every function the part of \p Ch the callee does not
  /// export itself comes from matches an entry that covers it.
  bool coversThrough(const ChargedObligation &Ch, Covers Cover) const {
    if (Ch.ThroughTruncated || !Ch.Through)
      return false;
    return llvm::all_of(R.Owners[*Ch.Through], [&](EntityId Id) {
      return llvm::any_of(entriesOf(Id),
                          [&](unsigned E) { return Cover(C.Allowlist[E]); });
    });
  }

  bool apiIsOpen(const ChargedObligation &Ch, const FileInfo &F) const {
    if (C.Api.All)
      return true;
    if (llvm::any_of(C.Api.Paths,
                     [&](const ScorePattern &P) { return P.match(F.Rel); }))
      return true;
    const ChargedEntity *E = Ch.Callee ? R.getEntity(*Ch.Callee) : nullptr;
    return E && llvm::any_of(C.Api.Functions, [&](const ScorePattern &P) {
             return matchesScope(P, E->Name);
           });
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
  /// Adds to the heat map N obligations (or an indirect call) of \p Ch that
  /// cost, of which \p CalleeTrusted more of the callee's own are trusted.
  void heat(const ChargedObligation &Ch, const FileInfo &F,
            const std::string &Function, llvm::StringRef Category,
            std::optional<ExportCounts::Slot> Slot, uint64_t N, uint64_t Weight,
            uint64_t CalleeTrusted);
  void rankCost(const FileInfo &F, const std::string &Function, uint64_t Unsafe,
                uint64_t Penalty);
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
    Key.Check = (E && E->TrustedHolder ? CalleeUnknown : OutsideLinkUnit).str();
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

  std::vector<FileInfo> Files;
  std::vector<ScoreSection> FileSections;
  ScoreSection Excluded;
  /// The entries that match each entity of R.Entities, in order.
  std::vector<llvm::SmallVector<unsigned, 1>> EntityEntries;
  std::map<std::string, UnsafetyScoreReport::Ranked> FileCosts;
  std::map<std::string, UnsafetyScoreReport::Ranked> FunctionCosts;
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
  /// What the checked `lifetimebound` annotations of each function the link
  /// unit defines discharge: obligations and what they would cost.
  std::map<EntityId, std::pair<uint64_t, uint64_t>> LifetimeBoundCredits;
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
    llvm::StringRef Name = E.Name;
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
    if (E.Name.isLiteral()) {
      // Without its escapes, as `WTF::RefPtr::operator\*`.
      if (Scopes.count(E.Name.literalPrefix()))
        AddScope(E.Name.literalPrefix());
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

void ReportBuilder::rankCost(const FileInfo &F, const std::string &Function,
                             uint64_t Unsafe, uint64_t Penalty) {
  if (F.Excluded || (!Penalty && !Unsafe))
    return;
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
    addTo(S.Indirect.Calls, 1);
    if (std::optional<unsigned> Entry =
            ownersEntry(Ch, [](const UnsafetyScoreConfig::AllowlistEntry &E) {
              return E.IndirectCalls;
            })) {
      addTo(S.Indirect.Allowlisted, 1);
      credit(*Entry, F, 1, W);
      return;
    }
    addTo(S.Indirect.Penalty, W);
    addTo(S.Penalty, W);
    S.Origins[Origin.str()].add(1, W);
    rankCost(F, Function, 0, W);
    heat(Ch, F, Function, Origin, std::nullopt, 1, W, 0);
    return;
  }

  bool NotCounted = Ch.Origin == ChargeOrigin::ApiFallback && !apiIsOpen(Ch, F);
  bool HasCallee = Ch.Origin != ChargeOrigin::Body && Ch.Callee;
  auto InForce = [&](Mechanism M) { return inForce(F, M); };
  R.forEachPart(Ch, [&](const ChargePart &P) {
    uint64_t Weight = C.Weight.of(P.Category);
    auto WeightOf = [&](uint64_t N) {
      return llvm::SaturatingMultiply(Weight, N);
    };
    addTo(S.Obligations, P.Count);
    auto &Row = S.Matrix[toString(P.Category).str()];
    if (NotCounted) {
      Row["not-counted"].add({P.Count, 0, WeightOf(P.Count)});
      return;
    }
    auto [V, M] = verdict(P.By, P.Conditional, InForce);
    if (rank(V) == 2) {
      Row[(toString(V) + ":" + toString(M)).str()].add(
          {P.Count, 0, WeightOf(P.Count)});
      if (M == Mechanism::OwnerInvariant && Ch.Trusts && !F.Excluded)
        creditOwner(*Ch.Trusts, P.Count, WeightOf(P.Count));
      if (M == Mechanism::UncheckedAnnotation && Ch.Trusts && !F.Excluded)
        creditUnchecked(*Ch.Trusts,
                        P.Category == ObligationCategory::Escape ? "noescape"
                                                                 : "nonnull",
                        P.Count, WeightOf(P.Count));
      if (M == Mechanism::LifetimeBound && Ch.Trusts && !F.Excluded) {
        const ChargedEntity *E = R.getEntity(*Ch.Trusts);
        if (E && E->TrustedAt) {
          creditUnchecked(*Ch.Trusts, "lifetimebound", P.Count,
                          WeightOf(P.Count));
        } else {
          auto &[N, W] = LifetimeBoundCredits[*Ch.Trusts];
          addTo(N, P.Count);
          addTo(W, WeightOf(P.Count));
        }
      }
      return;
    }

    // Allowlisted: all of it, if its code is in trusted functions; what the
    // callee exports itself, and the rest if what it comes from is trusted
    // too, if the callee is.
    auto Cover = [&](const UnsafetyScoreConfig::AllowlistEntry &E) {
      return E.Categories[static_cast<unsigned>(P.Category)];
    };
    uint64_t Allowed = 0;
    std::optional<unsigned> Entry = ownersEntry(Ch, Cover);
    if (Entry) {
      Allowed = P.Count;
    } else if (HasCallee) {
      uint64_t All =
          P.Count > P.Own && coversThrough(Ch, Cover) ? P.Count : P.Own;
      for (unsigned E : entriesOf(*Ch.Callee))
        if (Cover(C.Allowlist[E])) {
          Entry = E;
          Allowed = All;
          break;
        }
    }
    if (Entry && Allowed) {
      Row["allowlisted"].add({Allowed, 0, WeightOf(Allowed)});
      credit(*Entry, F, Allowed, WeightOf(Allowed));
    }
    uint64_t N = P.Count - Allowed;
    if (!N)
      return;
    uint64_t W = WeightOf(N);
    addTo(S.Unsafe, N);
    if (V == Verdict::Suppressed) {
      Row[("suppressed:" + toString(M)).str()].add({N, W, 0});
      addTo(S.Suppressed, N);
      S.Suppressions[toString(M).str()].add(N, W);
    } else {
      Row["unsafe"].add({N, W, 0});
    }
    // What each conditional family not in force here would discharge.
    for (Mechanism Cond : ConditionalMechanisms) {
      if (InForce(Cond))
        continue;
      auto [V2, M2] = verdict(P.By, P.Conditional, [&](Mechanism X) {
        return X == Cond || InForce(X);
      });
      if (rank(V2) == 2)
        S.Counterfactuals[toString(Cond).str()].add(N, W);
    }
    addTo(S.Penalty, W);
    S.Origins[Origin.str()].add(N, W);
    rankCost(F, Function, N, W);
    // What the callee exports itself is trusted, the rest costs.
    heat(Ch, F, Function, toString(P.Category), P.Slot, N, Weight, Allowed);
  });
}

void ReportBuilder::heat(const ChargedObligation &Ch, const FileInfo &F,
                         const std::string &Function, llvm::StringRef Category,
                         std::optional<ExportCounts::Slot> Slot, uint64_t N,
                         uint64_t Weight, uint64_t CalleeTrusted) {
  if (!Heat || F.Excluded)
    return;
  auto Add = [&](UnsafetyScoreHeatMap::View V, const FileInfo &At,
                 unsigned Line, const std::string &Fn, uint64_t Count) {
    uint64_t P = llvm::SaturatingMultiply(Weight, Count);
    if (At.Excluded) {
      addTo(Heat->ExcludedSources, P);
      return;
    }
    UnsafetyScoreHeatMap::ViewData &D = Heat->Views[V];
    D.Lines[{At.Rel, Line}].add(Category, Count, P);
    D.Functions[{At.Rel, Fn}].add(Category, Count, P);
  };
  Add(UnsafetyScoreHeatMap::Paid, F, Ch.At.Line, Function, N);
  // The obligations of a call or a fallback come from its sources, in
  // order, as many as each stands for; the first CalleeTrusted of those of
  // the callee are trusted (the callee may bring more of its own, through
  // its other parameters).
  uint64_t Rest = N;
  if (Slot && Ch.Sources) {
    for (const ChargeSource &S : R.Sources[*Ch.Sources]) {
      if (!Rest)
        break;
      if (S.Slot != *Slot)
        continue;
      uint64_t Count = S.Count;
      if (Ch.Callee && S.Function == *Ch.Callee) {
        uint64_t Trusted = std::min(Count, CalleeTrusted);
        CalleeTrusted -= Trusted;
        Count -= Trusted;
      }
      uint64_t Take = std::min(Count, Rest);
      if (!Take)
        continue;
      Rest -= Take;
      Add(UnsafetyScoreHeatMap::ComesFrom, Files[S.At.File], S.At.Line,
          displayName(S.Function), Take);
    }
  }
  if (!Rest)
    return;
  Add(UnsafetyScoreHeatMap::ComesFrom, F, Ch.At.Line, Function, Rest);
  if (Slot)
    addTo(Heat->Unattributed, llvm::SaturatingMultiply(Weight, Rest));
}

llvm::Expected<UnsafetyScoreReport> ReportBuilder::build(unsigned Top) {
  UnsafetyScoreReport Out;
  if (Heat)
    Heat->Root = C.Root;
  Out.Fingerprint = C.Fingerprint;
  Out.SectionFingerprints = C.SectionFingerprints;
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
  llvm::append_range(Out.Warnings, C.Warnings);
  Out.SystemRoots = R.SystemRoots;
  std::set<std::pair<std::string, SystemRootKind>> Unexpected;
  for (SystemRootSet &Set : Out.SystemRoots) {
    Out.TranslationUnits += Set.TranslationUnits;
    for (SystemRoot &Root : Set.Roots) {
      if (Root.Identity.empty())
        Root.Identity = Root.Kind == SystemRootKind::Given
                            ? C.relativePath(Root.Path).str()
                            : Root.Path;
      if (Root.Unexpected)
        Unexpected.insert({Root.Path, Root.Kind});
    }
  }
  if (R.SystemRoots.size() > 1)
    Out.Warnings.push_back(
        "the translation units trusted " +
        std::to_string(R.SystemRoots.size()) +
        " different sets of system roots: code one trusts as system code, "
        "another may score");
  for (const auto &[Path, Kind] : Unexpected)
    Out.Warnings.push_back(
        (Kind == SystemRootKind::Sysroot
             ? "the sysroot '" + Path +
                   "' has neither SDKSettings.json nor usr/include"
             : "the builtin headers '" + Path + "' have no stddef.h") +
        ": the code it trusts as system code may be the project's");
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
    if (S.Obligations || S.Indirect.Calls)
      AddWithParents(F.Component, &S);
  }
  Out.Excluded = std::move(Excluded);
  for (auto &[Name, S] : Components)
    Out.Components.push_back({Name, std::move(S)});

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
                                 unsigned Top, UnsafetyScoreHeatMap *HeatMap) {
  return ReportBuilder(Result, Config, HeatMap).build(Top);
}

//===----------------------------------------------------------------------===//
// JSON
//===----------------------------------------------------------------------===//

using llvm::json::Array;
using llvm::json::Object;
using llvm::json::Value;

constexpr int64_t ReportVersion = 1;

static Value amount(uint64_t N) { return std::to_string(N); }

static Value signedAmount(int64_t N) {
  return (N > 0 ? "+" : "") + std::to_string(N);
}

static Object tallyToJSON(const ScoreTally &T) {
  return Object{{"obligations", amount(T.Obligations)},
                {"penalty", amount(T.Penalty)}};
}

static Object tallyMapToJSON(const std::map<std::string, ScoreTally> &M) {
  Object Obj;
  for (const auto &[K, T] : M)
    Obj[K] = tallyToJSON(T);
  return Obj;
}

static Object sectionToJSON(const ScoreSection &S) {
  Object Categories;
  std::map<std::string, ScoreTally> Costs = S.byCategory();
  Object Matrix;
  for (const auto &[Category, Row] : S.Matrix) {
    uint64_t All = 0;
    Object Cells;
    for (const auto &[Outcome, Cell] : Row) {
      addTo(All, Cell.Obligations);
      Cells[Outcome] = Object{{"obligations", amount(Cell.Obligations)},
                              {"penalty", amount(Cell.Penalty)},
                              {"credit", amount(Cell.Credit)}};
    }
    Matrix[Category] = std::move(Cells);
    const ScoreTally &Cost = Costs[Category];
    Categories[Category] = Object{{"obligations", amount(All)},
                                  {"unsafe", amount(Cost.Obligations)},
                                  {"penalty", amount(Cost.Penalty)}};
  }
  return Object{{"penalty", amount(S.Penalty)},
                {"obligations", amount(S.Obligations)},
                {"unsafe", amount(S.Unsafe)},
                {"suppressed", amount(S.Suppressed)},
                {"categories", std::move(Categories)},
                {"matrix", std::move(Matrix)},
                {"suppressions", tallyMapToJSON(S.Suppressions)},
                {"counterfactuals", tallyMapToJSON(S.Counterfactuals)},
                {"origins", tallyMapToJSON(S.Origins)},
                {"indirect_calls",
                 Object{{"calls", amount(S.Indirect.Calls)},
                        {"penalty", amount(S.Indirect.Penalty)},
                        {"allowlisted", amount(S.Indirect.Allowlisted)}}}};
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

static Array strings(const std::vector<std::string> &V) {
  Array A;
  for (const std::string &S : V)
    A.push_back(S);
  return A;
}

static Array rootSetsToJSON(const std::vector<SystemRootSet> &V) {
  Array A;
  for (const SystemRootSet &Set : V) {
    Array Roots;
    for (const SystemRoot &Root : Set.Roots)
      Roots.push_back(Object{{"path", Root.Path},
                             {"kind", toString(Root.Kind)},
                             {"identity", Root.Identity}});
    A.push_back(Object{{"translation_units", Set.TranslationUnits},
                       {"roots", std::move(Roots)}});
  }
  return A;
}

llvm::json::Value ssaf::toJSON(const UnsafetyScoreReport &R) {
  Object Sections;
  for (const auto &[K, V] : R.SectionFingerprints)
    Sections[K] = V;
  Object Config{{"fingerprint", R.Fingerprint},
                {"sections", std::move(Sections)},
                {"root", R.RootAsWritten},
                {"weights", weightsToJSON(R.Weight)},
                {"conditional_in_force", strings(R.InForce)},
                {"open_api", R.OpenApi == "open"},
                {"open_api_scope", R.OpenApi}};

  Array Components;
  for (const UnsafetyScoreReport::Component &C : R.Components)
    Components.push_back(
        Object{{"name", C.Name}, {"total", sectionToJSON(C.Total)}});

  Array Allowlist;
  for (const UnsafetyScoreReport::AllowlistCredit &A : R.Allowlist)
    Allowlist.push_back(Object{{"key", A.Key},
                               {"owner", A.Owner},
                               {"discharges", strings(A.Discharges)},
                               {"matched", A.Entities != 0},
                               {"entities", amount(A.Entities)},
                               {"files", amount(A.Files)},
                               {"examples", strings(A.Examples)},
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
  uint64_t UncheckedCredit = 0, LifetimeBoundCredit = 0;
  for (const UnsafetyScoreReport::Annotation &A : R.Annotations) {
    Object Obj{{"kind", A.Kind}, {"name", A.Name},     {"file", A.File},
               {"line", A.Line}, {"column", A.Column}, {"check", A.Check}};
    if (A.Param)
      Obj["param"] = *A.Param;
    bool LifetimeBound = A.Kind == "lifetimebound";
    if (uncheckedLabel(A.Check) || LifetimeBound) {
      if (uncheckedLabel(A.Check))
        addTo(UncheckedCredit, A.Credit);
      if (LifetimeBound)
        addTo(LifetimeBoundCredit, A.Credit);
      Obj["obligations"] = amount(A.Obligations);
      Obj["credit"] = amount(A.Credit);
    }
    (A.Trusted ? Trusted : Untrusted).push_back(std::move(Obj));
  }

  Object Root{
      {"version", ReportVersion},
      {"analysis_version", UnsafetyScoreAnalysisVersion},
      {"link_unit", R.LinkUnit},
      {"config", std::move(Config)},
      {"total", sectionToJSON(R.Total)},
      {"excluded", sectionToJSON(R.Excluded)},
      {"credits", Object{{"allowlist", amount(allowlistCredit(R))},
                         {"not_counted", amount(R.Total.credit("not-counted"))},
                         {"conditional", amount(conditionalCredit(R.Total))},
                         {"owner_invariant", amount(OwnerCredit)},
                         {"unchecked_annotation", amount(UncheckedCredit)},
                         {"lifetimebound", amount(LifetimeBoundCredit)}}},
      {"components", std::move(Components)},
      {"top_files", rankedToJSON(R.TopFiles, "file")},
      {"top_functions", rankedToJSON(R.TopFunctions, "function")},
      {"allowlist", std::move(Allowlist)},
      {"owner_invariants", std::move(Owners)},
      {"annotations", Object{{"trusted", std::move(Trusted)},
                             {"untrusted", std::move(Untrusted)}}},
      {"translation_units", R.TranslationUnits},
      {"system_roots", rootSetsToJSON(R.SystemRoots)},
      {"warnings", strings(R.Warnings)}};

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
    Object Attribution;
    for (const auto &[K, V] : D->Attribution)
      Attribution[K] = signedAmount(V);
    Root["delta"] =
        Object{{"baseline_fingerprint", D->BaselineFingerprint},
               {"baseline_link_unit", D->BaselineLinkUnit},
               {"config_changed", D->ConfigChanged},
               {"changed_sections", strings(D->ChangedSections)},
               {"weights_changed", D->WeightsChanged},
               {"analysis_changed", D->BaselineAnalysisVersion.has_value()},
               {"system_roots_changed", D->SystemRootsChanged},
               {"exact", D->Exact},
               {"penalty", ChangeToJSON(D->Penalty)},
               {"excluded_penalty", ChangeToJSON(D->ExcludedPenalty)},
               {"allowlist_credit", ChangeToJSON(D->AllowlistCredit)},
               {"components", Changes(D->Components)},
               {"categories", Changes(D->Categories)},
               {"allowlist", Changes(D->Allowlist)},
               {"attribution", std::move(Attribution)}};
  }
  return Root;
}

//===----------------------------------------------------------------------===//
// Delta
//===----------------------------------------------------------------------===//

static llvm::Expected<uint64_t> readAmount(const Value *V,
                                           llvm::StringRef What) {
  uint64_t N = 0;
  if (V) {
    if (std::optional<llvm::StringRef> S = V->getAsString();
        S && !S->getAsInteger(10, N))
      return N;
    if (std::optional<int64_t> I = V->getAsInteger(); I && *I >= 0)
      return static_cast<uint64_t>(*I);
  }
  return llvm::createStringError("baseline report: expected an amount at '%s'",
                                 What.str().c_str());
}

/// Reads the weights a report writes (weightsToJSON). A category added since
/// the first version of the report (Union, Escape) may be missing from it: it
/// has the weight of \p Current then, so that it does not count as a change.
/// The weight per unprotected level of an indirect call that reports before
/// analysis version 5 have is not read: indirect calls no longer have one.
static llvm::Expected<UnsafetyScoreConfig::Weights>
readWeights(const Object *Obj, const UnsafetyScoreConfig::Weights &Current) {
  UnsafetyScoreConfig::Weights W;
  const Object *Categories = Obj ? Obj->getObject("categories") : nullptr;
  const Object *Indirect = Obj ? Obj->getObject("indirect_call") : nullptr;
  if (!Categories || !Indirect)
    return llvm::createStringError("baseline report: expected weights");
  for (unsigned I = 0; I < NumObligationCategories; ++I) {
    auto C = static_cast<ObligationCategory>(I);
    llvm::StringRef Name = toString(C);
    if ((C == ObligationCategory::Union || C == ObligationCategory::Escape) &&
        !Categories->get(Name)) {
      W.Category[I] = Current.Category[I];
      continue;
    }
    llvm::Expected<uint64_t> N = readAmount(Categories->get(Name), Name);
    if (!N)
      return N.takeError();
    W.Category[I] = *N;
  }
  llvm::Expected<uint64_t> Base = readAmount(Indirect->get("base"), "base");
  if (!Base)
    return Base.takeError();
  W.IndirectBase = *Base;
  return W;
}

/// \returns what the obligations and indirect calls that cost in \p S would
/// cost under the weights \p W.
static uint64_t rescore(const ScoreSection &S,
                        const UnsafetyScoreConfig::Weights &W) {
  uint64_t Total = 0;
  for (const auto &[Category, Cost] : S.byCategory())
    addTo(Total, llvm::SaturatingMultiply(W.of(*categoryFromString(Category)),
                                          Cost.Obligations));
  auto Indirect = S.Origins.find("indirect-call");
  uint64_t Calls =
      Indirect == S.Origins.end() ? 0 : Indirect->second.Obligations;
  addTo(Total, llvm::SaturatingMultiply(W.IndirectBase, Calls));
  return Total;
}

/// \returns the credit of the cells of \p S whose outcome starts with one of
/// \p Prefixes, under the weights \p W.
static uint64_t creditUnder(const ScoreSection &S,
                            llvm::ArrayRef<std::string> Prefixes,
                            const UnsafetyScoreConfig::Weights &W) {
  uint64_t Total = 0;
  for (const auto &[Category, Row] : S.Matrix)
    for (const auto &[Outcome, Cell] : Row)
      if (llvm::any_of(Prefixes, [&, &Outcome = Outcome](const std::string &P) {
            return llvm::StringRef(Outcome).starts_with(P);
          }))
        addTo(Total,
              llvm::SaturatingMultiply(W.of(*categoryFromString(Category)),
                                       Cell.Obligations));
  return Total;
}

static std::vector<std::string> conditionalOutcomes() {
  std::vector<std::string> Out;
  for (Mechanism M : ConditionalMechanisms)
    for (Verdict V : {Verdict::Discharged, Verdict::Trapped})
      Out.push_back((toString(V) + ":" + toString(M)).str());
  return Out;
}

llvm::Error ssaf::compareWithBaseline(UnsafetyScoreReport &R,
                                      const llvm::json::Value &Baseline,
                                      const UnsafetyScoreReport *Rescored) {
  const Object *Root = Baseline.getAsObject();
  if (!Root || Root->getInteger("version") != ReportVersion)
    return llvm::createStringError(
        "baseline report: expected a report of version %d",
        static_cast<int>(ReportVersion));
  const Object *Config = Root->getObject("config");
  const Object *Total = Root->getObject("total");
  const Object *Excluded = Root->getObject("excluded");
  const Object *Credits = Root->getObject("credits");
  const Array *Components = Root->getArray("components");
  const Array *Allowlist = Root->getArray("allowlist");
  if (!Config || !Total || !Excluded || !Credits || !Components || !Allowlist)
    return llvm::createStringError("baseline report: missing sections");

  UnsafetyScoreReport::Delta D;
  D.BaselineLinkUnit = Root->getString("link_unit").value_or("").str();
  if (D.BaselineLinkUnit != R.LinkUnit)
    R.Warnings.push_back("the baseline is a report of link unit '" +
                         D.BaselineLinkUnit + "', not '" + R.LinkUnit + "'");
  D.BaselineFingerprint = Config->getString("fingerprint").value_or("").str();
  D.ConfigChanged = D.BaselineFingerprint != R.Fingerprint;
  if (const Object *Sections = Config->getObject("sections"))
    for (const auto &[K, V] : R.SectionFingerprints)
      if (Sections->getString(K) != llvm::StringRef(V))
        D.ChangedSections.push_back(K);
  llvm::Expected<UnsafetyScoreConfig::Weights> BaselineWeights =
      readWeights(Config->getObject("weights"), R.Weight);
  if (!BaselineWeights)
    return BaselineWeights.takeError();
  D.WeightsChanged = !(*BaselineWeights == R.Weight);
  // Reports before the version of the analysis was recorded are version 1.
  int64_t AnalysisVersion = Root->getInteger("analysis_version").value_or(1);
  if (AnalysisVersion != UnsafetyScoreAnalysisVersion)
    D.BaselineAnalysisVersion = static_cast<unsigned>(AnalysisVersion);
  // The roots, by what they are: each set as the kinds and identities of its
  // roots. Reports before the roots were recorded have none.
  using Identities = std::set<std::pair<std::string, std::string>>;
  std::set<Identities> BaselineRoots, CurrentRoots;
  if (const Array *Sets = Root->getArray("system_roots"))
    for (const Value &Set : *Sets) {
      Identities Roots;
      const Object *SetObj = Set.getAsObject();
      if (const Array *Dirs = SetObj ? SetObj->getArray("roots") : nullptr)
        for (const Value &Dir : *Dirs)
          if (const Object *Obj = Dir.getAsObject())
            Roots.insert({Obj->getString("kind").value_or("").str(),
                          Obj->getString("identity").value_or("").str()});
      BaselineRoots.insert(std::move(Roots));
    }
  for (const SystemRootSet &Set : R.SystemRoots) {
    Identities Roots;
    for (const SystemRoot &Root : Set.Roots)
      Roots.insert({toString(Root.Kind).str(), Root.Identity});
    CurrentRoots.insert(std::move(Roots));
  }
  D.SystemRootsChanged = BaselineRoots != CurrentRoots;
  // The change the configuration does not explain.
  std::string RestKey = D.BaselineAnalysisVersion ? "analysis"
                        : D.SystemRootsChanged    ? "environment"
                                                  : "code";

  auto Read = [](const Object *O, llvm::StringRef Key) {
    return readAmount(O ? O->get(Key) : nullptr, Key);
  };
  llvm::Expected<uint64_t> Penalty = Read(Total, "penalty");
  if (!Penalty)
    return Penalty.takeError();
  D.Penalty = {*Penalty, R.Total.Penalty};
  llvm::Expected<uint64_t> ExcludedBefore = Read(Excluded, "penalty");
  if (!ExcludedBefore)
    return ExcludedBefore.takeError();
  D.ExcludedPenalty = {*ExcludedBefore, R.Excluded.Penalty};
  llvm::Expected<uint64_t> AllowlistBefore = Read(Credits, "allowlist");
  if (!AllowlistBefore)
    return AllowlistBefore.takeError();
  D.AllowlistCredit = {*AllowlistBefore, allowlistCredit(R)};

  for (const Value &V : *Components) {
    const Object *C = V.getAsObject();
    std::optional<llvm::StringRef> Name =
        C ? C->getString("name") : std::nullopt;
    if (!Name)
      return llvm::createStringError("baseline report: unnamed component");
    llvm::Expected<uint64_t> P = Read(C->getObject("total"), "penalty");
    if (!P)
      return P.takeError();
    D.Components[Name->str()].Before = *P;
  }
  for (const UnsafetyScoreReport::Component &C : R.Components)
    D.Components[C.Name].After = C.Total.Penalty;

  if (const Object *Categories = Total->getObject("categories"))
    for (const auto &[K, V] : *Categories) {
      llvm::Expected<uint64_t> P = Read(V.getAsObject(), "penalty");
      if (!P)
        return P.takeError();
      D.Categories[K.str()].Before = *P;
    }
  for (const auto &[K, T] : R.Total.byCategory())
    D.Categories[K].After = T.Penalty;
  for (const auto &[K, M] : R.Total.Matrix)
    D.Categories[K];

  // Keyed by the key of the entries, which the configuration keeps unique.
  for (const Value &V : *Allowlist) {
    const Object *A = V.getAsObject();
    std::optional<llvm::StringRef> Key = A ? A->getString("key") : std::nullopt;
    if (!Key)
      return llvm::createStringError("baseline report: allowlist entry "
                                     "without a key");
    llvm::Expected<uint64_t> P = Read(A, "penalty");
    if (!P)
      return P.takeError();
    D.Allowlist[Key->str()].Before = *P;
  }
  for (const UnsafetyScoreReport::AllowlistCredit &A : R.Allowlist)
    D.Allowlist[A.Key].After = A.Penalty;

  if (Rescored && Rescored->Fingerprint != D.BaselineFingerprint) {
    R.Warnings.push_back("the baseline configuration is not the one the "
                         "baseline report was computed with; the change is "
                         "estimated");
    Rescored = nullptr;
  }
  if (Rescored) {
    // Exact: the current code under both configurations.
    D.Exact = true;
    D.Attribution["config"] =
        UnsafetyScoreReport::Change{Rescored->Total.Penalty, R.Total.Penalty}
            .delta();
    D.Attribution[RestKey] =
        UnsafetyScoreReport::Change{*Penalty, Rescored->Total.Penalty}.delta();
    R.Compared = std::move(D);
    return llvm::Error::success();
  }

  // What the changes of the configuration explain, estimated from the
  // change of what they credit, under the weights of the baseline (the
  // change of the weights is what the costing obligations cost more or
  // less); the code explains the rest.
  int64_t Rest = D.Penalty.delta();
  auto UnderBaselineWeights = [&](uint64_t Now,
                                  llvm::ArrayRef<std::string> Prefixes) {
    if (!D.WeightsChanged)
      return Now;
    uint64_t AtCurrent = creditUnder(R.Total, Prefixes, R.Weight);
    return llvm::SaturatingAdd(
        Now - std::min(Now, AtCurrent),
        creditUnder(R.Total, Prefixes, *BaselineWeights));
  };
  auto Attribute = [&](llvm::StringRef Name, int64_t Part) {
    D.Attribution[Name.str()] = Part;
    int64_t Diff;
    if (llvm::SubOverflow(Rest, Part, Diff))
      Diff = Part > 0 ? std::numeric_limits<int64_t>::min()
                      : std::numeric_limits<int64_t>::max();
    Rest = Diff;
  };
  if (D.WeightsChanged)
    Attribute("weights",
              UnsafetyScoreReport::Change{rescore(R.Total, *BaselineWeights),
                                          R.Total.Penalty}
                  .delta());
  auto Changed = [&](llvm::StringRef Section) {
    return llvm::is_contained(D.ChangedSections, Section);
  };
  if (Changed("allowlist"))
    Attribute(
        "allowlist",
        -UnsafetyScoreReport::Change{
            D.AllowlistCredit.Before,
            UnderBaselineWeights(D.AllowlistCredit.After, {"allowlisted"})}
             .delta());
  for (auto [Section, Key, Now, Prefixes] :
       {std::tuple{"open_api", "not_counted", R.Total.credit("not-counted"),
                   std::vector<std::string>{"not-counted"}},
        std::tuple{"conditional", "conditional", conditionalCredit(R.Total),
                   conditionalOutcomes()}}) {
    if (!Changed(Section))
      continue;
    llvm::Expected<uint64_t> Before = Read(Credits, Key);
    if (!Before)
      return Before.takeError();
    Attribute(Section,
              -UnsafetyScoreReport::Change{*Before,
                                           UnderBaselineWeights(Now, Prefixes)}
                   .delta());
  }
  if (Changed("exclude") || Changed("root"))
    Attribute("exclude",
              -UnsafetyScoreReport::Change{
                  D.ExcludedPenalty.Before,
                  D.WeightsChanged ? rescore(R.Excluded, *BaselineWeights)
                                   : D.ExcludedPenalty.After}
                   .delta());
  D.Attribution[RestKey] = Rest;
  R.Compared = std::move(D);
  return llvm::Error::success();
}

//===----------------------------------------------------------------------===//
// Text
//===----------------------------------------------------------------------===//

namespace {

/// Millipoints as points with three decimals.
struct Points {
  uint64_t Millipoints;
  friend llvm::raw_ostream &operator<<(llvm::raw_ostream &OS, Points P) {
    return OS << P.Millipoints / 1000 << "."
              << llvm::format("%03u", unsigned(P.Millipoints % 1000));
  }
};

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
     << " of " << S.Obligations << " obligations cost (" << S.Suppressed
     << " suppressed), " << S.Indirect.Calls << " indirect calls\n";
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
  auto Tallies = [&](llvm::StringRef Title,
                     const std::map<std::string, ScoreTally> &M) {
    if (M.empty())
      return;
    OS << Indent << Title << ":\n";
    for (const auto &[K, T] : M)
      printTally(OS, Deeper, K, T.Obligations, T.Penalty);
  };
  Tallies("suppressions", S.Suppressions);
  Tallies("would no longer cost if in force everywhere", S.Counterfactuals);
  Tallies("by origin", S.Origins);
  if (S.Indirect.Calls)
    OS << Indent << "indirect calls: " << S.Indirect.Calls << " ("
       << S.Indirect.Allowlisted << " allowlisted), penalty "
       << Points{S.Indirect.Penalty} << "\n";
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
  for (const std::string &W : R.Warnings)
    OS << "warning: " << W << "\n";
  OS << "\nTotal\n";
  printSection(OS, R.Total, "  ");

  if (!R.Components.empty()) {
    OS << "\nComponents\n";
    for (const UnsafetyScoreReport::Component &C : R.Components) {
      size_t Depth = llvm::count(C.Name, '/');
      std::string Indent(2 + 2 * Depth, ' ');
      printTally(OS, Indent, C.Name, C.Total.Unsafe, C.Total.Penalty, "unsafe");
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
           << (A.Entities > A.Examples.size() ? ", ..." : "");
      OS << "\n";
    }
  }

  if (!R.OwnerInvariants.empty()) {
    OS << "\nOwner invariants (trusted)\n";
    for (const UnsafetyScoreReport::OwnerInvariantCredit &O :
         R.OwnerInvariants) {
      printTally(OS, "  ", O.Name, O.Obligations, O.Penalty, "discharged");
      OS << "    defined at "
         << (O.File.empty() ? std::string("(unknown)")
                            : O.File + ":" + std::to_string(O.Line) + ":" +
                                  std::to_string(O.Column))
         << "\n";
    }
  }

  // Trusted ones come first.
  for (bool Trusted : {true, false}) {
    bool Header = false;
    for (const UnsafetyScoreReport::Annotation &A : R.Annotations) {
      if (A.Trusted != Trusted)
        continue;
      if (!Header)
        OS << (Trusted ? "\nTrusted annotations\n"
                       : "\nUntrusted annotations (credit withdrawn)\n");
      Header = true;
      OS << "  " << A.Kind << " " << A.Name;
      if (A.Param)
        OS << " param " << *A.Param;
      OS << " at "
         << (A.File.empty() ? std::string("(unknown)")
                            : A.File + ":" + std::to_string(A.Line) + ":" +
                                  std::to_string(A.Column))
         << ": ";
      if (std::optional<llvm::StringRef> Label = uncheckedLabel(A.Check))
        OS << *Label << ", " << Points{A.Credit} << " points (" << A.Obligations
           << (A.Obligations == 1 ? " obligation)" : " obligations)");
      else if (A.Kind == "lifetimebound" && A.Trusted)
        OS << A.Check << ", " << Points{A.Credit} << " points ("
           << A.Obligations
           << (A.Obligations == 1 ? " obligation)" : " obligations)");
      else
        OS << A.Check;
      OS << "\n";
    }
  }

  OS << "\nExcluded\n";
  printSection(OS, R.Excluded, "  ");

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
    if (D->WeightsChanged)
      OS << "  the weights changed\n";
    if (D->BaselineAnalysisVersion)
      OS << "  the analysis changed (version " << *D->BaselineAnalysisVersion
         << " -> " << UnsafetyScoreAnalysisVersion << ")\n";
    if (D->SystemRootsChanged)
      OS << "  the environment changed: other system roots\n";
    OS << "  excluded penalty: " << SignedPoints{D->ExcludedPenalty.delta()}
       << "\n";
    OS << "  allowlist credit: " << SignedPoints{D->AllowlistCredit.delta()}
       << "\n";
    for (const auto &[K, V] : D->Attribution)
      OS << "  explained by " << llvm::left_justify(K, 20) << " "
         << SignedPoints{V} << (D->Exact ? "" : " (estimated)") << "\n";
    auto Changes =
        [&](llvm::StringRef Title,
            const std::map<std::string, UnsafetyScoreReport::Change> &M) {
          bool Any = false;
          for (const auto &[K, C] : M) {
            if (!C.delta())
              continue;
            if (!Any)
              OS << "  " << Title << ":\n";
            Any = true;
            OS << "    " << llvm::left_justify(K, 30) << " "
               << SignedPoints{C.delta()} << "\n";
          }
        };
    Changes("components", D->Components);
    Changes("categories", D->Categories);
    Changes("allowlist credit", D->Allowlist);
  }
}
