//===- UnsafetyScoreAnalysis.cpp ------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The whole-program step of the unsafety score; see UnsafetyScoreAnalysis.h.
//
//===----------------------------------------------------------------------===//

#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScoreAnalysis.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "clang/ScalableStaticAnalysis/Analyses/VirtualMethodFamily/VirtualMethodFamily.h"
#include "clang/ScalableStaticAnalysis/Core/Model/EntityId.h"
#include "clang/ScalableStaticAnalysis/Core/WholeProgramAnalysis/AnalysisRegistry.h"
#include "clang/ScalableStaticAnalysis/Core/WholeProgramAnalysis/DerivedAnalysis.h"
#include "clang/ScalableStaticAnalysis/Core/WholeProgramAnalysis/SummaryAnalysis.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/GraphTraits.h"
#include "llvm/ADT/SCCIterator.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/MathExtras.h"
#include <algorithm>
#include <map>
#include <utility>

using namespace clang;
using namespace ssaf;

//===----------------------------------------------------------------------===//
// Result
//===----------------------------------------------------------------------===//

llvm::StringRef ssaf::toString(ChargeOrigin O) {
  switch (O) {
  case ChargeOrigin::Body:
    return "body";
  case ChargeOrigin::Call:
    return "call";
  case ChargeOrigin::BodyFallback:
    return "body-fallback";
  case ChargeOrigin::ApiFallback:
    return "api-fallback";
  case ChargeOrigin::IndirectCall:
    return "indirect-call";
  }
  llvm_unreachable("unknown ChargeOrigin");
}

std::optional<ChargeOrigin> ssaf::chargeOriginFromString(llvm::StringRef Name) {
  return llvm::StringSwitch<std::optional<ChargeOrigin>>(Name)
      .Case("body", ChargeOrigin::Body)
      .Case("call", ChargeOrigin::Call)
      .Case("body-fallback", ChargeOrigin::BodyFallback)
      .Case("api-fallback", ChargeOrigin::ApiFallback)
      .Case("indirect-call", ChargeOrigin::IndirectCall)
      .Default(std::nullopt);
}

const ChargedEntity *UnsafetyScoreResult::getEntity(EntityId Id) const {
  auto It =
      llvm::lower_bound(Entities, Id, [](const ChargedEntity &E, EntityId Id) {
        return E.Id < Id;
      });
  return It != Entities.end() && It->Id == Id ? &*It : nullptr;
}

/// Whether the call or fallback \p C charges the slot \p S of its counts.
static bool paysSlot(const ChargedObligation &C, ExportCounts::Slot S) {
  if (C.Origin != ChargeOrigin::Call)
    return true;
  // A forwarding argument charges only what it decides.
  return !C.Forwards ||
         (S == ExportCounts::LifetimeArgument &&
          C.LifetimeBy != Mechanism::None) ||
         (S == ExportCounts::EscapeArgument && C.EscapeBy != Mechanism::None) ||
         (S == ExportCounts::EscapeInto && C.IntoBy != Mechanism::None);
}

void UnsafetyScoreResult::forEachPart(
    const ChargedObligation &C,
    llvm::function_ref<void(const ChargePart &)> Fn) const {
  switch (C.Origin) {
  case ChargeOrigin::Body:
    Fn({C.Count, C.Category, C.By, C.Conditional});
    return;
  case ChargeOrigin::IndirectCall:
    return;
  case ChargeOrigin::BodyFallback:
  case ChargeOrigin::ApiFallback:
  case ChargeOrigin::Call:
    break;
  }
  const ExportCounts &Row = Counts[C.Counts];
  bool AtCall = C.Origin == ChargeOrigin::Call;
  for (unsigned I = 0; I < ExportCounts::NumSlots; ++I) {
    auto S = static_cast<ExportCounts::Slot>(I);
    if (!Row[S] || !paysSlot(C, S))
      continue;
    Mechanism By = Mechanism::None;
    llvm::ArrayRef<ConditionalVerdict> Conditional;
    if (AtCall && S == ExportCounts::LifetimeArgument) {
      By = C.LifetimeBy;
      if (By == Mechanism::None && !C.Forwards)
        Conditional = C.Conditional;
    }
    if (AtCall && S == ExportCounts::EscapeArgument)
      By = C.EscapeBy;
    if (AtCall && S == ExportCounts::EscapeInto)
      By = C.IntoBy;
    Fn({Row[S], ExportCounts::getCategory(S), By, Conditional});
  }
}

namespace {

//===----------------------------------------------------------------------===//
// Strongly connected components
//===----------------------------------------------------------------------===//

/// A graph on nodes 0..N-1, with a root reaching every node, for
/// llvm::scc_iterator.
struct SCCGraph {
  struct Node {
    unsigned Index = 0;
    llvm::SmallVector<Node *, 2> Succ;
  };
  std::vector<Node> Nodes;
  Node Root;
};

} // namespace

template <> struct llvm::GraphTraits<SCCGraph *> {
  using NodeRef = SCCGraph::Node *;
  using ChildIteratorType = llvm::SmallVector<NodeRef, 2>::iterator;
  static NodeRef getEntryNode(SCCGraph *G) { return &G->Root; }
  static ChildIteratorType child_begin(NodeRef N) { return N->Succ.begin(); }
  static ChildIteratorType child_end(NodeRef N) { return N->Succ.end(); }
};

namespace {

/// \returns the strongly connected components of the graph whose successors
/// are \p Successors, callees first: a component comes after every component
/// it has an edge to. \p Of receives the component of each node.
std::vector<std::vector<unsigned>>
findSCCs(const std::vector<std::vector<unsigned>> &Successors,
         std::vector<unsigned> &Of) {
  SCCGraph G;
  G.Nodes.resize(Successors.size());
  G.Root.Index = Successors.size();
  for (auto [I, Succ] : llvm::enumerate(Successors)) {
    G.Nodes[I].Index = I;
    for (unsigned S : Succ)
      G.Nodes[I].Succ.push_back(&G.Nodes[S]);
    G.Root.Succ.push_back(&G.Nodes[I]);
  }
  std::vector<std::vector<unsigned>> Components;
  Of.assign(Successors.size(), 0);
  for (auto It = llvm::scc_begin(&G); !It.isAtEnd(); ++It) {
    if ((*It).front() == &G.Root)
      continue;
    auto &Members = Components.emplace_back();
    for (SCCGraph::Node *N : *It) {
      Of[N->Index] = Components.size() - 1;
      Members.push_back(N->Index);
    }
  }
  return Components;
}

//===----------------------------------------------------------------------===//
// The graph of the link unit
//===----------------------------------------------------------------------===//

/// The parameters an export depends on (Obligation::Params), sorted.
using ParamSet = std::vector<unsigned>;
/// Exports that depend on no single parameter, by the parameters they depend
/// on.
using NoParamExports = std::map<ParamSet, ExportCounts>;

struct Call {
  CallKind Kind;
  std::optional<EntityId> Callee;
  ChargeLocation At;
  /// With the `noescape` they trust unchecked (CallArgument::NoEscape) only
  /// where a summary locates the declaration.
  std::vector<CallArgument> Arguments;
  /// CallSite::NonNullResult, where a summary locates the declaration.
  std::optional<EntityId> NonNullResult = std::nullopt;
};

struct Function {
  explicit Function(EntityId Id) : Id(Id) {}

  EntityId Id;
  /// With File an index into the files of the link unit.
  std::optional<FunctionDefinition> Definition;
  /// The exported obligations that depend on each parameter.
  std::map<unsigned, ExportCounts> Own;
  /// Those that depend on several parameters, or on none.
  NoParamExports NoParam;
  std::vector<Call> Calls;
  bool Internal = false;
  /// For a function without a definition, the first by path of the files
  /// its summary refers to (where its fallback is charged), if any.
  std::optional<unsigned> FirstFile;
  /// UnsafetyScoreEntitySummary::OwnerInvariant, located in the link unit.
  std::optional<DeclarationLocation> OwnerInvariant;
  /// In a metric-only link unit, the code the function's charges are in
  /// (UnsafetyScoreEntitySummary::Group, or the function itself).
  std::optional<EntityId> Group;
};

/// Sets of entities, each sorted, by index: those of a base table, which is
/// not copied, then those added, each once.
class EntitySets {
public:
  explicit EntitySets(const std::vector<std::vector<EntityId>> *Base = nullptr)
      : Base(Base) {}

  size_t size() const { return baseSize() + Added.size(); }

  const std::vector<EntityId> &operator[](unsigned I) const {
    return I < baseSize() ? (*Base)[I] : Added[I - baseSize()];
  }

  /// \returns the index of \p Set, sorted and unique.
  unsigned intern(std::vector<EntityId> Set) {
    auto [It, Inserted] = Index.try_emplace(std::move(Set), size());
    if (Inserted)
      Added.push_back(It->first);
    return It->second;
  }

  /// \returns the index of the union of the sets \p Indices, sorted and
  /// unique.
  unsigned unite(llvm::ArrayRef<unsigned> Indices) {
    if (Indices.size() == 1)
      return Indices.front();
    std::vector<EntityId> Union;
    for (unsigned I : Indices)
      llvm::append_range(Union, (*this)[I]);
    llvm::sort(Union);
    Union.erase(llvm::unique(Union), Union.end());
    return intern(std::move(Union));
  }

  std::vector<std::vector<EntityId>> takeAdded() { return std::move(Added); }

private:
  size_t baseSize() const { return Base ? Base->size() : 0; }

  const std::vector<std::vector<EntityId>> *Base;
  std::vector<std::vector<EntityId>> Added;
  std::map<std::vector<EntityId>, unsigned> Index;
};

/// What the whole-program step needs of the UnsafetyScore summaries: the
/// body obligations, deduplicated; for each contributor, the counts of what
/// it exports and its calls. It is not serialized.
struct UnsafetyScoreGraphResult final : AnalysisResult {
  static AnalysisName analysisName() {
    return AnalysisName("UnsafetyScoreGraphResult");
  }
  bool isInternal() const override { return true; }

  std::vector<std::string> Files;
  /// Sorted by key and unique.
  std::vector<ChargedObligation> Body;
  /// Sorted by entity.
  std::vector<Function> Functions;
  /// Sorted and unique.
  std::vector<EntityId> AddressTaken;
  /// The sets of owners of the charges: first that of each function alone,
  /// indexed like Functions.
  std::vector<std::vector<EntityId>> Owners;
  /// The sets of system roots of the translation units, as
  /// UnsafetyScoreResult::SystemRoots.
  std::vector<SystemRootSet> SystemRoots;
  /// The declarations charges trust unchecked, each the first by path where
  /// a contributor sees it (UnsafetyScoreEntitySummary::TrustedDeclarations),
  /// with At.File an index into Files.
  std::map<EntityId, TrustedDeclaration> Trusted;
  /// Whether the summaries are metric-only (UnsafetyScoreResult::
  /// MetricOnly).
  bool MetricOnly = false;
};

void mergeBody(ChargedObligation &Into, const ChargedObligation &From) {
  Mechanism IntoBy = Into.By;
  mergeVerdict(Into.By, Into.Conditional, From.By, From.Conditional);
  Into.Trusts = mergeTrusts(Into.By, IntoBy, Into.Trusts, From.By, From.Trusts);
  Into.Count = std::max(Into.Count, From.Count);
}

/// Sorts \p Charges by key and merges those with the same key with \p Merge.
/// The merged charge is owned by the union of their owners in \p Owners.
template <typename MergeFn>
void sortAndMerge(std::vector<ChargedObligation> &Charges, EntitySets &Owners,
                  MergeFn Merge) {
  llvm::stable_sort(Charges,
                    [](const ChargedObligation &L, const ChargedObligation &R) {
                      return L.key() < R.key();
                    });
  llvm::SmallVector<unsigned, 4> Sets;
  size_t Out = 0;
  for (size_t I = 0; I < Charges.size();) {
    Sets.clear();
    size_t J = I;
    for (; J < Charges.size() && Charges[J].key() == Charges[I].key(); ++J) {
      if (Charges[J].Owners)
        Sets.push_back(*Charges[J].Owners);
      if (J != I)
        Merge(Charges[I], Charges[J]);
    }
    llvm::sort(Sets);
    Sets.erase(llvm::unique(Sets), Sets.end());
    if (!Sets.empty())
      Charges[I].Owners = Owners.unite(Sets);
    if (Out != I)
      Charges[Out] = std::move(Charges[I]);
    ++Out;
    I = J;
  }
  Charges.resize(Out);
}

/// \returns the parameters of the definition \p D declared `noescape`
/// whose annotation is trusted (see Checked annotations in UnsafetyScore.h).
llvm::SmallVector<unsigned, 2>
getTrustedNoEscape(const std::optional<FunctionDefinition> &D) {
  llvm::SmallVector<unsigned, 2> Params;
  if (D)
    for (const CheckedAnnotation &A : D->Annotations)
      if (A.Kind == AnnotationKind::NoEscape && A.Trusted)
        Params.push_back(A.Param);
  return Params;
}

/// Charges in the body the Escape obligation \p O, if its function exports
/// it as the very value of a parameter declared `noescape` whose annotation
/// is trusted (\p NoEscape): it promises the callers that it does not
/// escape, so the function is charged its escapes. What it points to, or is
/// computed from it (an Opaque export), is not what the annotation covers.
void chargeTrustedNoEscape(Obligation &O, llvm::ArrayRef<unsigned> NoEscape) {
  if (O.By != Mechanism::Exported || O.Category != ObligationCategory::Escape ||
      O.Export != ExportKind::Argument || !O.Param ||
      !llvm::is_contained(NoEscape, *O.Param))
    return;
  O.By = Mechanism::None;
  O.Param = std::nullopt;
}

/// \returns the first by file, line, column and expansion of the location
/// \p L and its candidates in other files \p Elsewhere, their files rewritten
/// with \p FileMap.
DeclarationLocation firstByPath(const DeclarationLocation &L,
                                llvm::ArrayRef<DeclarationLocation> Elsewhere,
                                llvm::ArrayRef<unsigned> FileMap) {
  DeclarationLocation First{FileMap[L.File], L.Line, L.Column, L.Expansion};
  for (const DeclarationLocation &E : Elsewhere)
    First = std::min(First, DeclarationLocation{FileMap[E.File], E.Line,
                                                E.Column, E.Expansion});
  return First;
}

class UnsafetyScoreGraphAnalysis final
    : public SummaryAnalysis<UnsafetyScoreGraphResult,
                             UnsafetyScoreEntitySummary> {
public:
  llvm::Error add(EntityId Id,
                  const UnsafetyScoreEntitySummary &Summary) override {
    // The marker of a translation unit is not a contributor: no call, charge
    // or entity refers to it. Nor is a file, which only has its path.
    if (Summary.TranslationUnit)
      TranslationUnits.push_back(&*Summary.TranslationUnit);
    else if (Summary.FilePath)
      FilePaths.try_emplace(Id, *Summary.FilePath);
    else
      Summaries.emplace_back(Id, &Summary);
    return llvm::Error::success();
  }

  llvm::Error finalize() override;

private:
  /// The summaries stay owned by the driver until the analysis finishes.
  std::vector<std::pair<EntityId, const UnsafetyScoreEntitySummary *>>
      Summaries;
  std::vector<const TranslationUnitFacts *> TranslationUnits;
  llvm::DenseMap<EntityId, llvm::StringRef> FilePaths;
};

llvm::Error UnsafetyScoreGraphAnalysis::finalize() {
  UnsafetyScoreGraphResult &R = getResult();
  llvm::sort(Summaries, llvm::less_first());

  std::map<llvm::StringRef, unsigned> Paths;
  for (const auto &[Id, S] : Summaries)
    for (EntityId File : S->Files) {
      auto It = FilePaths.find(File);
      if (It == FilePaths.end())
        return llvm::createStringError(
            "an UnsafetyScore summary refers to a file whose entity has no "
            "path");
      Paths.try_emplace(It->second, 0);
    }
  for (auto &[Path, Index] : Paths) {
    Index = R.Files.size();
    R.Files.push_back(Path.str());
  }
  std::map<std::vector<SystemRoot>, unsigned> RootSets;
  for (const TranslationUnitFacts *TU : TranslationUnits)
    ++RootSets[TU->SystemRoots];
  for (auto &[Roots, Count] : RootSets)
    R.SystemRoots.push_back({Roots, Count});
  size_t Metric =
      llvm::count_if(TranslationUnits, [](const TranslationUnitFacts *TU) {
        return TU->MetricOnly;
      });
  if (Metric && Metric != TranslationUnits.size())
    return llvm::createStringError(
        "the link unit mixes %zu translation units whose UnsafetyScore "
        "summaries are metric-only (--ssaf-unsafety-detail=metric) with %zu "
        "whose summaries are full: extract them all with the same detail",
        Metric, TranslationUnits.size() - Metric);
  R.MetricOnly = Metric;

  // The tallies of metric-only bodies, by the code they count: the
  // contributors that have the same code (UnsafetyScoreEntitySummary::Group)
  // count it once, each count being the largest of theirs, owned by those
  // that have it.
  struct CodeTally {
    unsigned File = ~0u;
    std::map<ObligationTally::Key, std::pair<uint64_t, std::vector<unsigned>>>
        Counts;
  };
  std::map<EntityId, CodeTally> Codes;

  std::vector<unsigned> FileMap;
  // The owner classes defined where a report can locate them: trusting any
  // other class (one no translation unit scores) decides nothing.
  llvm::DenseSet<EntityId> OwnerClasses;
  for (const auto &[Id, S] : Summaries)
    if (S->OwnerInvariant)
      OwnerClasses.insert(Id);
  for (const auto &[Id, S] : Summaries) {
    FileMap.clear();
    for (EntityId File : S->Files)
      FileMap.push_back(Paths.at(FilePaths.at(File)));
    auto Locate = [&](unsigned File, unsigned Line, unsigned Column,
                      uint64_t Expansion, unsigned Ordinal) {
      return ChargeLocation{FileMap[File], Line, Column, Expansion, Ordinal};
    };

    unsigned Owner = R.Functions.size();
    Function &F = R.Functions.emplace_back(Id);
    R.Owners.push_back({Id});
    F.Internal = S->Internal;
    if (const std::optional<DeclarationLocation> &D = S->OwnerInvariant)
      F.OwnerInvariant = firstByPath(*D, S->OwnerInvariantElsewhere, FileMap);
    if (S->Definition) {
      F.Definition = *S->Definition;
      F.Definition->setLocation(firstByPath(S->Definition->getLocation(),
                                            S->Definition->Elsewhere, FileMap));
      F.Definition->Elsewhere.clear();
    } else if (!FileMap.empty()) {
      F.FirstFile = *llvm::min_element(FileMap);
    }
    llvm::SmallVector<unsigned, 2> NoEscape = getTrustedNoEscape(F.Definition);
    for (TrustedDeclaration D : S->TrustedDeclarations) {
      D.At.File = FileMap[D.At.File];
      auto [It, Inserted] = R.Trusted.try_emplace(D.Decl, D);
      if (!Inserted && D < It->second)
        It->second = std::move(D);
    }
    // Trusting a class or a declaration no summary locates decides nothing.
    auto Untrusted = [&](Mechanism By, const std::optional<EntityId> &Trusts) {
      if (!Trusts)
        return false;
      return By == Mechanism::OwnerInvariant ? !OwnerClasses.contains(*Trusts)
                                             : !R.Trusted.count(*Trusts);
    };
    for (Obligation O : S->Obligations) {
      chargeTrustedNoEscape(O, NoEscape);
      std::optional<ExportCounts::Slot> Slot =
          O.By == Mechanism::Exported
              ? ExportCounts::getSlot(O.Category, O.Export)
              : std::nullopt;
      if (Slot) {
        ExportCounts &Counts = O.Param ? F.Own[*O.Param] : F.NoParam[O.Params];
        ++Counts[*Slot];
        continue;
      }
      ChargedObligation C;
      C.At = Locate(O.File, O.Line, O.Column, O.Expansion, O.Ordinal);
      C.Category = O.Category;
      assert(O.By != Mechanism::Exported &&
             "the format rejects an export of what the callee checks");
      C.By = O.By;
      C.Conditional = O.Conditional;
      C.Trusts = O.Trusts;
      if (Untrusted(O.By, O.Trusts)) {
        C.By = Mechanism::None;
        C.Conditional.clear();
        C.Trusts.reset();
      }
      C.Owners = Owner;
      R.Body.push_back(std::move(C));
    }
    // A metric-only body: its tally, counted with those of the same code.
    std::map<ObligationTally::Key, uint64_t> Tallied;
    for (ObligationTally T : S->Tally) {
      if (T.By == Mechanism::Exported) {
        // An escape of a parameter declared `noescape`, as
        // chargeTrustedNoEscape.
        assert(T.Param && "the format rejects an export without a parameter");
        if (!llvm::is_contained(NoEscape, *T.Param)) {
          uint64_t &N = F.Own[*T.Param][ExportCounts::EscapeArgument];
          N = llvm::SaturatingAdd(N, T.Count);
          continue;
        }
        T.By = Mechanism::None;
        T.Param.reset();
      }
      if (Untrusted(T.By, T.Trusts)) {
        T.By = Mechanism::None;
        T.Conditional.clear();
        T.Trusts.reset();
      }
      uint64_t &N = Tallied[ObligationTally::Key(T.key())];
      N = llvm::SaturatingAdd(N, T.Count);
    }
    if (!Tallied.empty()) {
      std::optional<unsigned> Home =
          F.Definition ? std::optional<unsigned>(F.Definition->File)
                       : F.FirstFile;
      if (!Home)
        return llvm::createStringError(
            "an UnsafetyScore summary with a tally refers to no file");
      CodeTally &Code = Codes[S->Group.value_or(Id)];
      Code.File = std::min(Code.File, *Home);
      for (const auto &[Key, N] : Tallied) {
        auto &[Max, Members] = Code.Counts[Key];
        Max = std::max(Max, N);
        Members.push_back(Owner);
      }
    }
    if (R.MetricOnly)
      F.Group = S->Group.value_or(Id);
    // What summary files count of the exports (the located ones are
    // counted above).
    for (const auto &[Param, Row] : S->ExportedFor)
      F.Own[Param].add(Row);
    for (const auto &[Params, Row] : S->ExportedForSeveral)
      F.NoParam[Params].add(Row);
    for (const CallSite &C : S->Calls) {
      F.Calls.push_back(
          Call{C.Kind, C.Callee,
               Locate(C.File, C.Line, C.Column, C.Expansion, C.Ordinal),
               C.Arguments, C.NonNullResult});
    }
    llvm::append_range(R.AddressTaken, S->AddressTaken);
  }
  // Trusting a declaration no summary locates decides nothing.
  for (Function &F : R.Functions)
    for (Call &C : F.Calls) {
      for (CallArgument &A : C.Arguments)
        if (A.NoEscape && !R.Trusted.count(*A.NoEscape))
          A.NoEscape.reset();
      if (C.NonNullResult && !R.Trusted.count(*C.NonNullResult))
        C.NonNullResult.reset();
    }
  EntitySets Unions(&R.Owners);
  // One charge per count of the tally of each code, located by its file and
  // told apart by the code and an ordinal.
  for (auto &[Group, Code] : Codes) {
    unsigned Ordinal = 0;
    for (auto &[Key, Entry] : Code.Counts) {
      const auto &[Category, By, Conditional, Trusts, Param] = Key;
      ChargedObligation C;
      C.At = {Code.File, 0, 0, 0, Ordinal++};
      C.Category = Category;
      C.By = By;
      C.Conditional = Conditional;
      C.Trusts = Trusts;
      C.Count = Entry.first;
      C.Group = Group;
      C.Owners = Unions.unite(Entry.second);
      R.Body.push_back(std::move(C));
    }
  }
  sortAndMerge(R.Body, Unions, mergeBody);
  for (std::vector<EntityId> &Set : Unions.takeAdded())
    R.Owners.push_back(std::move(Set));
  llvm::sort(R.AddressTaken);
  R.AddressTaken.erase(llvm::unique(R.AddressTaken), R.AddressTaken.end());
  Summaries.clear();
  TranslationUnits.clear();
  return llvm::Error::success();
}

//===----------------------------------------------------------------------===//
// The charges
//===----------------------------------------------------------------------===//

/// \returns how many obligations \p Row counts, saturating.
uint64_t totalOf(const ExportCounts &Row) {
  uint64_t N = 0;
  for (uint64_t C : Row.Counts)
    N = llvm::SaturatingAdd(N, C);
  return N;
}

class Charger {
public:
  Charger(const UnsafetyScoreGraphResult &Graph,
          const VirtualMethodFamilyAnalysisResult &Families)
      : Graph(Graph), Families(Families), Owners(&Graph.Owners) {}

  void run(UnsafetyScoreResult &Out);

private:
  /// What a call reaches.
  struct Target {
    /// The callee is not known: the call is indirect, or virtual without a
    /// known override family that has a definition.
    bool Indirect = false;
    /// No function the call may reach has a definition in the link unit:
    /// it is indirect, or a direct call of a function without one. What its
    /// arguments pass is charged (CallArgument::IfUnknown).
    bool Unknown = false;
    /// The functions with a summary it is charged: those it may call, or,
    /// for a virtual call, every method of the family until the override is
    /// chosen (see run), then that one.
    llvm::SmallVector<unsigned, 1> Functions;
    /// For a virtual call, the override family.
    std::optional<EntityId> Family;
  };

  /// An edge of the parameter graph: the argument of a call forwards the
  /// parameter of the source node to that of \c To, deciding its Lifetime
  /// and Escape Argument and Into exports or not.
  struct Edge {
    unsigned To;
    bool LifetimeDecided = false;
    bool EscapeDecided = false;
    bool IntoDecided = false;
    /// The source node is the implicit object parameter of the caller, which
    /// only takes the exports that ExportCounts::isForObject: the others are
    /// charged at the call.
    bool FromObject = false;
    /// The argument is only computed from the parameter of the source node
    /// (CallArgument::ForwardsOpaque): what it does not decide is exported
    /// as Opaque exports, the Argument ones among them.
    bool Opaque = false;
  };

  enum class Fallback { None, Dead, Body, Api };

  void resolveCalls();
  void findFallbacks();
  /// Computes what each parameter exports and brings, for the calls as
  /// Targets charges them.
  void computeExports();
  /// Charges each virtual call into a family with definitions the method of
  /// the family that exports the most obligations, as computeExports last
  /// costed them (with no virtual call charged anything).
  void chooseOverrides();
  /// \returns how many obligations the method \p Method exports, for all
  /// its parameters.
  uint64_t exportedTotal(unsigned Method) const;
  void buildParameterGraph();
  void propagate();
  void propagateNoParam();
  void chargeCalls();
  void chargeFallbacks();

  /// \returns whether the parameter \p Param of the function \p Fn is
  /// declared `noescape` with a trusted annotation: what escapes through
  /// the calls forwarding it is charged at them, as in its body, rather than
  /// to its callers.
  bool keepsEscapes(unsigned Fn, unsigned Param) const {
    return Param != ImplicitObjectParam &&
           llvm::is_contained(
               getTrustedNoEscape(Graph.Functions[Fn].Definition), Param);
  }

  /// Adds to \p Charged what of the exports \p Exports of a callee a call
  /// with the arguments \p Args is charged: what depends on none of the
  /// parameters an argument forwards; the rest, if \p Moved is set, to
  /// \p Moved, by the parameters of the caller forwarded (whose `this` only
  /// takes the exports that ExportCounts::isForObject).
  static void splitNoParam(llvm::ArrayRef<CallArgument> Args,
                           const NoParamExports &Exports, ExportCounts &Charged,
                           NoParamExports *Moved);

  unsigned newNode() {
    Own.emplace_back();
    Edges.emplace_back();
    return Own.size() - 1;
  }

  unsigned paramNode(unsigned Fn, unsigned Param) {
    auto [It, Inserted] = ParamNodes.try_emplace({Fn, Param}, 0);
    if (Inserted)
      It->second = newNode();
    return It->second;
  }

  /// \returns the node of the parameter \p Param of what \p T calls, if any.
  std::optional<unsigned> calleeNode(const Target &T, unsigned Param);

  /// \returns the parameters with a node of what \p T calls.
  llvm::SmallVector<unsigned, 4> calleeParams(const Target &T) const;

  /// \returns the node of what a callee that is not known may do with what
  /// the argument \p A passes, if \p T is such a call and it passes
  /// anything (CallArgument::IfUnknown).
  std::optional<unsigned> unknownNode(const Target &T,
                                      const CallArgument &A) const {
    if (!T.Unknown || !A.IfUnknown)
      return std::nullopt;
    return UnknownNodes[static_cast<unsigned>(*A.IfUnknown)];
  }

  /// \returns what decides the Escape obligation a callee that is not known
  /// is charged for \p A: what the argument is, or else a `noescape` trusted
  /// unchecked.
  static Mechanism unknownEscapeBy(const CallArgument &A) {
    if (A.Escape == Mechanism::None && A.NoEscape)
      return Mechanism::UncheckedAnnotation;
    return A.Escape;
  }

  unsigned addRow(const ExportCounts &Row) {
    Rows.push_back(Row);
    return Rows.size() - 1;
  }

  void mergeCharge(ChargedObligation &Into, const ChargedObligation &From);

  const UnsafetyScoreGraphResult &Graph;
  const VirtualMethodFamilyAnalysisResult &Families;

  llvm::DenseMap<EntityId, unsigned> FunctionIndex;
  /// Indexed like Graph.Functions, then like their calls.
  std::vector<std::vector<Target>> Targets;
  std::vector<Fallback> Fallbacks;
  /// The methods of each override family that have a summary.
  std::map<EntityId, llvm::SmallVector<unsigned, 2>> Members;

  std::map<std::pair<unsigned, unsigned>, unsigned> ParamNodes;
  /// The nodes of what a callee that is not known may do with a pointer
  /// (one Lifetime, Bounds and Escape obligation) and a reference (an Escape
  /// obligation), by UnknownArgument.
  std::array<unsigned, 2> UnknownNodes = {};
  /// The sets of owners, those of the graph first.
  EntitySets Owners;
  /// What each node of the parameter graph exports itself, and its edges.
  std::vector<ExportCounts> Own;
  std::vector<std::vector<Edge>> Edges;
  /// The counts of the charges: first those of the nodes, once propagated.
  std::vector<ExportCounts> Rows;
  /// Indexed like Graph.Functions: what depends on no single parameter of
  /// the function, its own and what the calls of the functions it forwards
  /// some of those parameters to bring (as if they were inlined, where it
  /// would depend on its parameters), transitively, by the parameters of the
  /// function it depends on; the component of the graph of the calls
  /// forwarding some parameter.
  std::vector<NoParamExports> NoParamRows;
  std::vector<unsigned> NoParamComponent;
  std::vector<ChargedObligation> Charges;
};

std::optional<unsigned> Charger::calleeNode(const Target &T, unsigned Param) {
  assert(T.Functions.size() == 1 && "a call is charged one function");
  if (auto It = ParamNodes.find({T.Functions.front(), Param});
      It != ParamNodes.end())
    return It->second;
  return std::nullopt;
}

llvm::SmallVector<unsigned, 4> Charger::calleeParams(const Target &T) const {
  llvm::SmallVector<unsigned, 4> Params;
  for (unsigned Fn : T.Functions)
    for (auto It = ParamNodes.lower_bound({Fn, 0});
         It != ParamNodes.end() && It->first.first == Fn; ++It)
      Params.push_back(It->first.second);
  llvm::sort(Params);
  Params.erase(llvm::unique(Params), Params.end());
  return Params;
}

void Charger::mergeCharge(ChargedObligation &Into,
                          const ChargedObligation &From) {
  // The callee of an internal function differs between copies of the call:
  // which copy is first depends on the link order.
  if (Into.Callee != From.Callee)
    Into.Callee = std::nullopt;
  if (Into.Override != From.Override)
    Into.Override = std::nullopt;
  switch (Into.Origin) {
  case ChargeOrigin::Body:
    mergeBody(Into, From);
    return;
  case ChargeOrigin::IndirectCall:
    return;
  case ChargeOrigin::BodyFallback:
  case ChargeOrigin::ApiFallback:
  case ChargeOrigin::Call:
    break;
  }
  // A copy that does not forward charges what it does not decide; merged
  // with one that does, everything is charged, with the worse verdicts.
  if (Into.Forwards != From.Forwards)
    Into.Forwards = std::nullopt;
  // Each count is that of the copy that decides it worse, so that a
  // discharged ×5 and an unsafe ×1 do not make an unsafe ×5; the larger at
  // the same verdict.
  ExportCounts Mine = Rows[Into.Counts];
  ExportCounts Theirs = Rows[From.Counts];
  ExportCounts Row;
  for (unsigned S = 0; S < ExportCounts::NumSlots; ++S)
    Row.Counts[S] = std::max(Mine.Counts[S], Theirs.Counts[S]);
  if (Into.Origin == ChargeOrigin::Call) {
    auto Pick = [&](ExportCounts::Slot S, unsigned MineRank,
                    unsigned TheirRank) {
      if (MineRank != TheirRank)
        Row[S] = MineRank < TheirRank ? Mine[S] : Theirs[S];
    };
    Pick(ExportCounts::LifetimeArgument,
         getMergeRank(Into.LifetimeBy, Into.Conditional),
         getMergeRank(From.LifetimeBy, From.Conditional));
    mergeVerdict(Into.LifetimeBy, Into.Conditional, From.LifetimeBy,
                 From.Conditional);
    std::vector<ConditionalVerdict> None;
    Pick(ExportCounts::EscapeArgument, getMergeRank(Into.EscapeBy, None),
         getMergeRank(From.EscapeBy, None));
    Mechanism IntoEscapeBy = Into.EscapeBy;
    mergeVerdict(Into.EscapeBy, None, From.EscapeBy, None);
    Into.Trusts = mergeTrusts(Into.EscapeBy, IntoEscapeBy, Into.Trusts,
                              From.EscapeBy, From.Trusts);
    Pick(ExportCounts::EscapeInto, getMergeRank(Into.IntoBy, None),
         getMergeRank(From.IntoBy, None));
    mergeVerdict(Into.IntoBy, None, From.IntoBy, None);
  }
  Into.Counts = addRow(Row);
}

void Charger::run(UnsafetyScoreResult &Out) {
  for (auto [I, F] : llvm::enumerate(Graph.Functions))
    FunctionIndex[F.Id] = I;
  resolveCalls();
  findFallbacks();
  // Once with the virtual calls charged nothing, to cost the methods by what
  // they export but through other virtual calls (a decorator forwarding to
  // its family would otherwise cost at least as much as the worst method,
  // and be chosen, a cycle that brings nothing); once with each virtual call
  // charged the method chosen. The fallbacks and the unresolved calls above
  // count every method a virtual call may reach.
  for (std::vector<Target> &Calls : Targets)
    for (Target &T : Calls)
      if (T.Family)
        T.Functions.clear();
  computeExports();
  chooseOverrides();
  computeExports();

  Charges = Graph.Body;
  chargeCalls();
  chargeFallbacks();
  sortAndMerge(Charges, Owners,
               [&](ChargedObligation &Into, const ChargedObligation &From) {
                 mergeCharge(Into, From);
               });

  // The rows the charges use, sorted and unique.
  auto HasCounts = [](const ChargedObligation &C) {
    return C.Origin != ChargeOrigin::Body &&
           C.Origin != ChargeOrigin::IndirectCall;
  };
  std::vector<ExportCounts> Table;
  for (const ChargedObligation &C : Charges)
    if (HasCounts(C))
      Table.push_back(Rows[C.Counts]);
  llvm::sort(Table);
  Table.erase(llvm::unique(Table), Table.end());
  for (ChargedObligation &C : Charges)
    if (HasCounts(C))
      C.Counts =
          unsigned(llvm::lower_bound(Table, Rows[C.Counts]) - Table.begin());

  // Likewise, the sets of owners, each copied once.
  std::vector<unsigned> Used;
  for (const ChargedObligation &C : Charges)
    if (C.Owners)
      Used.push_back(*C.Owners);
  llvm::sort(Used);
  Used.erase(llvm::unique(Used), Used.end());
  llvm::stable_sort(
      Used, [&](unsigned L, unsigned R) { return Owners[L] < Owners[R]; });
  std::vector<std::vector<EntityId>> OwnerTable;
  llvm::DenseMap<unsigned, unsigned> NewIndex;
  for (unsigned I : Used) {
    if (OwnerTable.empty() || OwnerTable.back() != Owners[I])
      OwnerTable.push_back(Owners[I]);
    NewIndex[I] = OwnerTable.size() - 1;
  }
  for (ChargedObligation &C : Charges)
    if (C.Owners)
      C.Owners = NewIndex.lookup(*C.Owners);

  // The names of the entities the charges refer to.
  llvm::DenseSet<EntityId> Referred;
  for (const std::vector<EntityId> &Set : OwnerTable)
    Referred.insert(Set.begin(), Set.end());
  for (const ChargedObligation &C : Charges)
    for (std::optional<EntityId> Id : {C.Callee, C.Override, C.Trusts})
      if (Id)
        Referred.insert(*Id);
  // The annotations reports list, trusted or not, and the functions they
  // annotate.
  for (const Function &F : Graph.Functions) {
    if (!F.Definition || F.Definition->Annotations.empty())
      continue;
    Referred.insert(F.Id);
    for (const CheckedAnnotation &A : F.Definition->Annotations)
      Out.Annotations.push_back({F.Id, F.Definition->getLocation(), A});
  }
  // The declarations trusted unchecked have no summary of their own, unless
  // they are contributors too (a global variable holding a pointer to a
  // function); those trusting them name and locate them.
  llvm::DenseSet<EntityId> TrustedUnchecked;
  for (const ChargedObligation &C : Charges)
    if (C.Trusts && (C.By == Mechanism::UncheckedAnnotation ||
                     C.EscapeBy == Mechanism::UncheckedAnnotation))
      TrustedUnchecked.insert(*C.Trusts);
  for (EntityId Id : Referred) {
    std::optional<ChargedEntity> E;
    if (auto It = FunctionIndex.find(Id); It != FunctionIndex.end()) {
      const Function &F = Graph.Functions[It->second];
      // Named by reports, from the USR. Its file is that of its definition.
      std::optional<unsigned> File;
      if (F.Definition)
        File = F.Definition->File;
      else if (F.OwnerInvariant)
        File = F.OwnerInvariant->File;
      E = ChargedEntity{Id, "", File, F.Internal, F.OwnerInvariant};
    }
    if (TrustedUnchecked.contains(Id)) {
      const TrustedDeclaration &D = Graph.Trusted.at(Id);
      if (!E)
        E = ChargedEntity{Id, D.Name, D.At.File, D.Internal};
      E->TrustedAt = D.At;
      E->TrustedHolder = D.Holder;
    }
    if (E)
      Out.Entities.push_back(std::move(*E));
  }
  llvm::sort(Out.Entities, [](const ChargedEntity &L, const ChargedEntity &R) {
    return L.Id < R.Id;
  });

  Out.Files = Graph.Files;
  Out.SystemRoots = Graph.SystemRoots;
  Out.MetricOnly = Graph.MetricOnly;
  Out.Counts = std::move(Table);
  Out.Owners = std::move(OwnerTable);
  Out.Charges = std::move(Charges);
}

void Charger::splitNoParam(llvm::ArrayRef<CallArgument> Args,
                           const NoParamExports &Exports, ExportCounts &Charged,
                           NoParamExports *Moved) {
  for (const auto &[Params, Row] : Exports) {
    ParamSet All, NotObject;
    for (const CallArgument &A : Args)
      if (A.Forwards && llvm::binary_search(Params, A.Param)) {
        All.push_back(*A.Forwards);
        if (*A.Forwards != ImplicitObjectParam)
          NotObject.push_back(*A.Forwards);
      }
    for (ParamSet *Set : {&All, &NotObject}) {
      llvm::sort(*Set);
      Set->erase(llvm::unique(*Set), Set->end());
    }
    for (unsigned I = 0; I < ExportCounts::NumSlots; ++I) {
      auto S = static_cast<ExportCounts::Slot>(I);
      if (!Row[S])
        continue;
      const ParamSet &To = ExportCounts::isForObject(S) ? All : NotObject;
      uint64_t *Into = nullptr;
      if (To.empty())
        Into = &Charged[S];
      else if (Moved)
        Into = &(*Moved)[To][S];
      if (Into)
        *Into = llvm::SaturatingAdd(*Into, Row[S]);
    }
  }
}

void Charger::propagateNoParam() {
  size_t N = Graph.Functions.size();
  // The calls forwarding some parameter of the caller.
  std::vector<std::vector<unsigned>> Successors(N);
  for (size_t Fn = 0; Fn < N; ++Fn) {
    for (auto [C, T] : llvm::zip_equal(Graph.Functions[Fn].Calls, Targets[Fn]))
      if (!T.Indirect && llvm::any_of(C.Arguments, [](const CallArgument &A) {
            return A.Forwards;
          }))
        llvm::append_range(Successors[Fn], T.Functions);
    llvm::sort(Successors[Fn]);
    Successors[Fn].erase(llvm::unique(Successors[Fn]), Successors[Fn].end());
  }
  NoParamRows.assign(N, NoParamExports());
  // Callees first. The calls within a component move nothing: what they
  // would move would come back to them, and, but for a recursive call, they
  // are charged everything instead (see chargeCalls).
  for (const std::vector<unsigned> &Component :
       findSCCs(Successors, NoParamComponent)) {
    for (unsigned Fn : Component) {
      NoParamExports &Row = NoParamRows[Fn];
      Row = Graph.Functions[Fn].NoParam;
      for (auto [C, T] :
           llvm::zip_equal(Graph.Functions[Fn].Calls, Targets[Fn])) {
        if (T.Indirect)
          continue;
        for (unsigned To : T.Functions) {
          if (NoParamComponent[To] == NoParamComponent[Fn])
            continue;
          ExportCounts Charged;
          NoParamExports Moved;
          splitNoParam(C.Arguments, NoParamRows[To], Charged, &Moved);
          for (const auto &[Params, From] : Moved)
            Row[Params].add(From);
        }
      }
    }
  }
}

void Charger::resolveCalls() {
  for (const auto &[Method, Family] : Families.MethodFamilies)
    if (auto It = FunctionIndex.find(Method); It != FunctionIndex.end())
      Members[Family].push_back(It->second);
  for (auto &[Family, Methods] : Members)
    llvm::sort(Methods);

  Targets.resize(Graph.Functions.size());
  for (auto [Fn, F] : llvm::enumerate(Graph.Functions)) {
    for (const Call &C : F.Calls) {
      Target &T = Targets[Fn].emplace_back();
      if (C.Kind == CallKind::Indirect) {
        T.Indirect = T.Unknown = true;
        continue;
      }
      if (C.Kind == CallKind::Virtual) {
        auto Family = Families.MethodFamilies.find(*C.Callee);
        auto It = Family == Families.MethodFamilies.end()
                      ? Members.end()
                      : Members.find(Family->second);
        // No family, or none of its methods has a definition (a pure
        // virtual method with a default argument has a summary).
        if (It == Members.end() ||
            llvm::none_of(It->second, [&](unsigned Method) {
              return Graph.Functions[Method].Definition.has_value();
            })) {
          T.Indirect = T.Unknown = true;
          continue;
        }
        T.Family = Family->second;
        T.Functions.append(It->second);
        continue;
      }
      if (auto It = FunctionIndex.find(*C.Callee); It != FunctionIndex.end())
        T.Functions.push_back(It->second);
      T.Unknown = llvm::none_of(T.Functions, [&](unsigned Callee) {
        return Graph.Functions[Callee].Definition.has_value();
      });
    }
  }
}

void Charger::findFallbacks() {
  size_t N = Graph.Functions.size();
  std::vector<std::vector<unsigned>> Callees(N);
  for (size_t Caller = 0; Caller < N; ++Caller) {
    for (const Target &T : Targets[Caller])
      llvm::append_range(Callees[Caller], T.Functions);
    llvm::sort(Callees[Caller]);
    Callees[Caller].erase(llvm::unique(Callees[Caller]), Callees[Caller].end());
  }
  std::vector<unsigned> Of;
  std::vector<std::vector<unsigned>> Components = findSCCs(Callees, Of);
  std::vector<bool> Entered(Components.size());
  for (size_t Caller = 0; Caller < N; ++Caller)
    for (unsigned Callee : Callees[Caller])
      if (Of[Caller] != Of[Callee])
        Entered[Of[Callee]] = true;

  // A member pointer to a virtual method may call any method of its family.
  llvm::DenseSet<EntityId> AddressTaken(Graph.AddressTaken.begin(),
                                        Graph.AddressTaken.end());
  for (EntityId Id : Graph.AddressTaken) {
    auto Family = Families.MethodFamilies.find(Id);
    if (Family == Families.MethodFamilies.end())
      continue;
    if (auto It = Members.find(Family->second); It != Members.end())
      for (unsigned Method : It->second)
        AddressTaken.insert(Graph.Functions[Method].Id);
  }

  Fallbacks.assign(N, Fallback::None);
  for (size_t Fn = 0; Fn < N; ++Fn) {
    const Function &F = Graph.Functions[Fn];
    FunctionVisibility Vis =
        F.Definition ? F.Definition->Vis : FunctionVisibility::External;
    if (AddressTaken.contains(F.Id))
      Fallbacks[Fn] = Fallback::Body;
    else if (Vis == FunctionVisibility::External)
      Fallbacks[Fn] = Fallback::Api;
    else if (!Entered[Of[Fn]])
      Fallbacks[Fn] = Fallback::Dead;
  }
}

void Charger::computeExports() {
  Own.clear();
  Edges.clear();
  ParamNodes.clear();
  buildParameterGraph();
  propagate();
  propagateNoParam();
}

uint64_t Charger::exportedTotal(unsigned Method) const {
  uint64_t N = 0;
  auto Add = [&](const ExportCounts &Row) {
    N = llvm::SaturatingAdd(N, totalOf(Row));
  };
  for (auto It = ParamNodes.lower_bound({Method, 0});
       It != ParamNodes.end() && It->first.first == Method; ++It)
    Add(Rows[It->second]);
  for (const auto &[Params, Row] : NoParamRows[Method])
    Add(Row);
  return N;
}

void Charger::chooseOverrides() {
  // Whatever the link order: by what the method exports, then where it is
  // defined (the files are sorted by path). (Methods defined at one place,
  // the specializations of a template's, are the same code.)
  using Candidate = std::pair<unsigned, uint64_t>;
  auto Worse = [&](const Candidate &L, const Candidate &R) {
    if (L.second != R.second)
      return L.second > R.second;
    const Function &LF = Graph.Functions[L.first],
                   &RF = Graph.Functions[R.first];
    auto At = [](const FunctionDefinition &D) {
      return std::tie(D.File, D.Line, D.Column, D.Expansion);
    };
    return At(*LF.Definition) < At(*RF.Definition);
  };
  std::map<EntityId, unsigned> Chosen;
  for (const auto &[Family, Methods] : Members) {
    std::vector<Candidate> Candidates;
    for (unsigned Method : Methods)
      if (Graph.Functions[Method].Definition)
        Candidates.emplace_back(Method, exportedTotal(Method));
    if (Candidates.empty())
      continue;
    llvm::stable_sort(Candidates, Worse);
    Chosen[Family] = Candidates.front().first;
  }
  for (std::vector<Target> &Calls : Targets)
    for (Target &T : Calls)
      if (T.Family)
        T.Functions.assign({Chosen.at(*T.Family)});
}

void Charger::buildParameterGraph() {
  for (auto [Fn, F] : llvm::enumerate(Graph.Functions))
    for (const auto &[Param, Counts] : F.Own) {
      unsigned Node = paramNode(Fn, Param);
      Own[Node] = Counts;
    }
  // What a callee that is not known may do with what an argument passes.
  for (UnknownArgument K :
       {UnknownArgument::Pointer, UnknownArgument::Reference}) {
    unsigned Node = UnknownNodes[static_cast<unsigned>(K)] = newNode();
    Own[Node][ExportCounts::EscapeArgument] = 1;
    if (K == UnknownArgument::Pointer) {
      Own[Node][ExportCounts::LifetimeArgument] = 1;
      Own[Node][ExportCounts::Bounds] = 1;
    }
  }
  // A parameter may export nothing itself yet forward to another call.
  for (auto [Fn, F] : llvm::enumerate(Graph.Functions))
    for (auto [C, T] : llvm::zip_equal(F.Calls, Targets[Fn]))
      for (const CallArgument &A : C.Arguments) {
        if (!A.Forwards)
          continue;
        if (unknownNode(T, A)) {
          paramNode(Fn, *A.Forwards);
        } else if (!T.Unknown && !T.Functions.empty()) {
          paramNode(Fn, *A.Forwards);
          for (unsigned Callee : T.Functions)
            paramNode(Callee, A.Param);
        }
      }
  for (auto [Fn, F] : llvm::enumerate(Graph.Functions)) {
    for (auto [C, T] : llvm::zip_equal(F.Calls, Targets[Fn])) {
      if (!T.Unknown && T.Functions.empty())
        continue;
      for (const CallArgument &A : C.Arguments) {
        if (!A.Forwards)
          continue;
        std::optional<unsigned> To =
            T.Unknown ? unknownNode(T, A) : calleeNode(T, A.Param);
        if (!To)
          continue;
        unsigned From = paramNode(Fn, *A.Forwards);
        Mechanism EscapeBy = T.Unknown ? unknownEscapeBy(A) : A.Escape;
        // A trusted `noescape` parameter keeps what escapes through the
        // callee: it is charged at the call (chargeCalls).
        Edges[From].push_back(
            {*To, A.Lifetime != Mechanism::None,
             EscapeBy != Mechanism::None ||
                 (!A.ForwardsOpaque && keepsEscapes(Fn, *A.Forwards)),
             A.Into != Mechanism::None, *A.Forwards == ImplicitObjectParam,
             A.ForwardsOpaque});
      }
    }
  }
}

void Charger::propagate() {
  // The obligations of a class are decided by the same forwarding
  // arguments, and taken by the same parameters, so they propagate over the
  // same edges. An edge forwarding a value only computed from the parameter
  // (Edge::Opaque) brings no Argument exports as such: what the call does
  // not decide of them is brought as Opaque exports.
  struct Class {
    llvm::SmallVector<ExportCounts::Slot, 4> Slots;
    bool Edge::*DecidedBy;
    bool ForObject;
  };
  const Class Classes[] = {
      {{ExportCounts::LifetimeArgument}, &Edge::LifetimeDecided, false},
      {{ExportCounts::EscapeArgument}, &Edge::EscapeDecided, false},
      {{ExportCounts::EscapeInto}, &Edge::IntoDecided, true},
      {{ExportCounts::LifetimeOpaque, ExportCounts::Bounds,
        ExportCounts::EscapeOpaque},
       nullptr,
       false},
      {{ExportCounts::Cast, ExportCounts::Union}, nullptr, true},
  };
  Rows.assign(Own.size(), ExportCounts());
  std::vector<std::vector<unsigned>> Successors(Own.size());
  std::vector<std::vector<const Edge *>> Taken(Own.size());
  std::vector<unsigned> Of;
  for (const Class &K : Classes) {
    for (size_t N = 0; N < Own.size(); ++N) {
      Successors[N].clear();
      Taken[N].clear();
      for (const Edge &E : Edges[N])
        if ((!K.DecidedBy || (!(E.*K.DecidedBy) && !E.Opaque)) &&
            (K.ForObject || !E.FromObject)) {
          Successors[N].push_back(E.To);
          Taken[N].push_back(&E);
        }
    }
    bool OpaqueClass =
        llvm::is_contained(K.Slots, ExportCounts::LifetimeOpaque);
    // Callees first, so every edge leaving a component reaches a component
    // that is done. A component is one inlined body: each of its nodes gets
    // what all of them export and what all the edges leaving it bring.
    for (const std::vector<unsigned> &Component : findSCCs(Successors, Of)) {
      ExportCounts Total;
      auto Add = [&](ExportCounts::Slot S, uint64_t N) {
        Total[S] = llvm::SaturatingAdd(Total[S], N);
      };
      for (unsigned N : Component) {
        for (ExportCounts::Slot S : K.Slots)
          Add(S, Own[N][S]);
        for (const Edge *E : Taken[N]) {
          if (Of[E->To] == Of[N])
            continue;
          const ExportCounts &To = Rows[E->To];
          for (ExportCounts::Slot S : K.Slots)
            Add(S, To[S]);
          if (!OpaqueClass || !E->Opaque)
            continue;
          if (!E->LifetimeDecided)
            Add(ExportCounts::LifetimeOpaque,
                To[ExportCounts::LifetimeArgument]);
          if (!E->EscapeDecided)
            Add(ExportCounts::EscapeOpaque, To[ExportCounts::EscapeArgument]);
          if (!E->IntoDecided)
            Add(ExportCounts::EscapeOpaque, To[ExportCounts::EscapeInto]);
        }
      }
      for (unsigned N : Component)
        for (ExportCounts::Slot S : K.Slots)
          Rows[N][S] = Total[S];
    }
  }
}

void Charger::chargeCalls() {
  // Charges what the node \p Node exports for the argument of \p Charge,
  // which says what the argument knows: what it decides, and the rest unless
  // the argument forwards a parameter of the caller \p Fn, whose it is
  // (as Opaque exports if \p Opaque, CallArgument::ForwardsOpaque).
  auto ChargeArgument = [&](unsigned Fn, ChargedObligation Charge,
                            unsigned Node, bool Opaque) {
    if (Rows[Node].empty())
      return;
    Charge.Counts = Node;
    if (Charge.Forwards == ImplicitObjectParam) {
      // The caller's `this` only takes the exports that
      // ExportCounts::isForObject (see propagate): the others are charged
      // here.
      ExportCounts Row = Rows[Node];
      for (unsigned I = 0; I < ExportCounts::NumSlots; ++I)
        if (ExportCounts::isForObject(ExportCounts::Slot(I)))
          Row.Counts[I] = 0;
      if (Row.empty())
        return;
      Charge.Counts = addRow(Row);
      Charge.Forwards = std::nullopt;
    } else if (Charge.Forwards && !Opaque &&
               keepsEscapes(Fn, *Charge.Forwards)) {
      // The caller's trusted `noescape` parameter does not take what
      // escapes through the callee (see buildParameterGraph): it is charged
      // here, as in the caller's body, with what the argument decides. The
      // rest is the caller's.
      ExportCounts Row;
      for (ExportCounts::Slot S :
           {ExportCounts::EscapeArgument, ExportCounts::LifetimeArgument,
            ExportCounts::EscapeInto})
        if (S == ExportCounts::EscapeArgument || paysSlot(Charge, S))
          Row[S] = Rows[Node][S];
      if (Row.empty())
        return;
      Charge.Counts = addRow(Row);
      Charge.Forwards = std::nullopt;
    } else if (Charge.Forwards && Charge.LifetimeBy == Mechanism::None &&
               Charge.EscapeBy == Mechanism::None &&
               Charge.IntoBy == Mechanism::None) {
      // What a forwarding argument does not decide is its caller's.
      return;
    }
    Charges.push_back(std::move(Charge));
  };
  auto Knows = [](ChargedObligation &Charge, const CallArgument &A) {
    Charge.LifetimeBy = A.Lifetime;
    Charge.Conditional = A.Conditional;
    Charge.EscapeBy = A.Escape;
    Charge.IntoBy = A.Into;
    Charge.Forwards = A.Forwards;
  };
  for (auto [Fn, F] : llvm::enumerate(Graph.Functions)) {
    for (auto [C, T] : llvm::zip_equal(F.Calls, Targets[Fn])) {
      ChargedObligation Call;
      Call.Origin = ChargeOrigin::Call;
      Call.At = C.At;
      Call.Callee = C.Callee;
      Call.Owners = Fn;
      Call.Group = F.Group;
      if (T.Indirect) {
        ChargedObligation Charge = Call;
        Charge.Origin = ChargeOrigin::IndirectCall;
        Charges.push_back(std::move(Charge));
      }
      // What any callee may do with what each argument passes, and the
      // declaration trusted for its non-null result, listed with a Null
      // obligation of the caller at the call (numbered from the top, apart
      // from the obligations of the body there).
      if (T.Unknown && C.NonNullResult) {
        ChargedObligation Charge;
        Charge.At = C.At;
        Charge.At.Ordinal = ~0u - C.At.Ordinal;
        Charge.Category = ObligationCategory::Null;
        Charge.By = Mechanism::UncheckedAnnotation;
        Charge.Trusts = C.NonNullResult;
        Charge.Owners = Fn;
        Charge.Group = F.Group;
        Charges.push_back(std::move(Charge));
      }
      if (T.Unknown) {
        for (const CallArgument &A : C.Arguments) {
          std::optional<unsigned> Node = unknownNode(T, A);
          if (!Node)
            continue;
          ChargedObligation Charge = Call;
          Charge.Param = A.Param;
          Knows(Charge, A);
          Charge.EscapeBy = unknownEscapeBy(A);
          if (Charge.EscapeBy == Mechanism::UncheckedAnnotation)
            Charge.Trusts = A.NoEscape;
          ChargeArgument(Fn, std::move(Charge), *Node, A.ForwardsOpaque);
        }
        continue;
      }
      if (T.Functions.empty())
        continue;

      // A virtual call records the method it is charged.
      if (T.Family)
        Call.Override = Graph.Functions[T.Functions.front()].Id;

      // What depends on no single parameter of the callee is the caller's
      // when the call forwards some parameter it depends on (see
      // propagateNoParam). Within a component of that graph, nothing is,
      // but what a recursive call forwards, which its caller has already.
      ExportCounts NoParam;
      for (unsigned Callee : T.Functions) {
        llvm::ArrayRef<CallArgument> Args = C.Arguments;
        if (Callee != Fn && NoParamComponent[Callee] == NoParamComponent[Fn])
          Args = {};
        splitNoParam(Args, NoParamRows[Callee], NoParam, nullptr);
      }
      if (!NoParam.empty()) {
        ChargedObligation Charge = Call;
        Charge.Counts = addRow(NoParam);
        Charges.push_back(std::move(Charge));
      }

      for (unsigned Param : calleeParams(T)) {
        std::optional<unsigned> Node = calleeNode(T, Param);
        if (!Node)
          continue;
        ChargedObligation Charge = Call;
        Charge.Param = Param;
        bool Opaque = false;
        if (auto A = llvm::find_if(C.Arguments,
                                   [Param = Param](const CallArgument &A) {
                                     return A.Param == Param;
                                   });
            A != C.Arguments.end()) {
          Knows(Charge, *A);
          Opaque = A->ForwardsOpaque;
        }
        ChargeArgument(Fn, std::move(Charge), *Node, Opaque);
      }
    }
  }
}

void Charger::chargeFallbacks() {
  for (auto [Fn, F] : llvm::enumerate(Graph.Functions)) {
    ChargeOrigin Origin;
    switch (Fallbacks[Fn]) {
    case Fallback::None:
    case Fallback::Dead:
      continue;
    case Fallback::Body:
      Origin = ChargeOrigin::BodyFallback;
      break;
    case Fallback::Api:
      Origin = ChargeOrigin::ApiFallback;
      break;
    }
    ChargedObligation Charge;
    Charge.Origin = Origin;
    Charge.Callee = F.Id;
    // A function without a definition (that has no location) is charged in
    // the first file its summary refers to.
    if (F.Definition)
      Charge.At = {F.Definition->File, F.Definition->Line, F.Definition->Column,
                   F.Definition->Expansion, 0};
    else if (F.FirstFile)
      Charge.At = {*F.FirstFile, 0, 0, 0, 0};
    else
      continue;
    ExportCounts NoParamRow;
    splitNoParam({}, NoParamRows[Fn], NoParamRow, nullptr);
    if (!NoParamRow.empty()) {
      ChargedObligation NoParamCharge = Charge;
      NoParamCharge.Counts = addRow(NoParamRow);
      Charges.push_back(std::move(NoParamCharge));
    }
    for (auto It = ParamNodes.lower_bound({Fn, 0});
         It != ParamNodes.end() && It->first.first == Fn; ++It) {
      if (Rows[It->second].empty())
        continue;
      ChargedObligation ParamCharge = Charge;
      ParamCharge.Param = It->first.second;
      ParamCharge.Counts = It->second;
      Charges.push_back(std::move(ParamCharge));
    }
  }
}

class UnsafetyScoreAnalysis final
    : public DerivedAnalysis<UnsafetyScoreResult, UnsafetyScoreGraphResult,
                             VirtualMethodFamilyAnalysisResult> {
public:
  llvm::Error
  initialize(const UnsafetyScoreGraphResult &Graph,
             const VirtualMethodFamilyAnalysisResult &Families) override {
    Charger(Graph, Families).run(getResult());
    return llvm::Error::success();
  }

  llvm::Expected<bool> step() override { return false; }
};

} // namespace

static AnalysisRegistry::Add<UnsafetyScoreGraphAnalysis>
    RegisterGraph("What the unsafety score needs of the UnsafetyScore "
                  "summaries of the link unit");

static AnalysisRegistry::Add<UnsafetyScoreAnalysis>
    RegisterAnalysis("The obligations the link unit is charged, each once");

namespace clang::ssaf {
// NOLINTNEXTLINE(misc-use-internal-linkage)
volatile int UnsafetyScoreAnalysisAnchorSource = 0;
} // namespace clang::ssaf
