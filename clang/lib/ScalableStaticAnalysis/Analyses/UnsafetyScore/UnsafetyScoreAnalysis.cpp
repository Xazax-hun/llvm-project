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
#include <algorithm>
#include <bitset>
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

std::optional<unsigned> ssaf::getRootedSlot(ExportCounts::Slot S) {
  const ExportCounts::Slot *It = llvm::find(RootedSlots, S);
  if (It == std::end(RootedSlots))
    return std::nullopt;
  return unsigned(It - std::begin(RootedSlots));
}

std::optional<unsigned> ssaf::getRootedSlot(ObligationCategory C) {
  // The rooted slots are those of one category, whatever the export kind.
  std::optional<ExportCounts::Slot> S =
      ExportCounts::getSlot(C, ExportKind::Opaque);
  return S ? getRootedSlot(*S) : std::nullopt;
}

const ChargedEntity *UnsafetyScoreResult::getEntity(EntityId Id) const {
  auto It =
      llvm::lower_bound(Entities, Id, [](const ChargedEntity &E, EntityId Id) {
        return E.Id < Id;
      });
  return It != Entities.end() && It->Id == Id ? &*It : nullptr;
}

/// Whether CallArgument::Opaque decides the slot \p S.
static bool isOpaqueSlot(ExportCounts::Slot S) {
  return S == ExportCounts::LifetimeOpaque || S == ExportCounts::EscapeOpaque;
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
         (S == ExportCounts::EscapeInto && C.IntoBy != Mechanism::None) ||
         (isOpaqueSlot(S) && C.OpaqueBy != Mechanism::None);
}

void UnsafetyScoreResult::forEachPart(
    const ChargedObligation &C,
    llvm::function_ref<void(const ChargePart &)> Fn) const {
  switch (C.Origin) {
  case ChargeOrigin::Body:
    Fn({1, C.Category, C.By, C.Conditional, C.Reported});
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
    if (AtCall && isOpaqueSlot(S))
      By = C.OpaqueBy;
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

struct Call {
  CallKind Kind;
  std::optional<EntityId> Callee;
  ChargeLocation At;
  /// With the `noescape` they trust unchecked (CallArgument::NoEscape) only
  /// where a summary locates the declaration.
  std::vector<CallArgument> Arguments;
};

struct Function {
  explicit Function(EntityId Id) : Id(Id) {}

  EntityId Id;
  /// With File an index into the files of the link unit.
  std::optional<FunctionDefinition> Definition;
  /// The exported obligations that depend on each parameter.
  std::map<unsigned, ExportCounts> Own;
  std::vector<Call> Calls;
  bool Internal = false;
  /// For a function without a definition, the first by path of the files
  /// its summary refers to (where its fallback is charged), if any.
  std::optional<unsigned> FirstFile;
  /// UnsafetyScoreEntitySummary::OwnerInvariant, located in the link unit.
  std::optional<DeclarationLocation> OwnerInvariant;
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
  /// unique; none, and nothing is interned, if it has more than \p Max
  /// elements.
  std::optional<unsigned>
  unite(llvm::ArrayRef<unsigned> Indices,
        size_t Max = std::numeric_limits<size_t>::max()) {
    if (Indices.size() == 1)
      return (*this)[Indices.front()].size() <= Max
                 ? std::optional(Indices.front())
                 : std::nullopt;
    std::vector<EntityId> Union;
    for (unsigned I : Indices)
      llvm::append_range(Union, (*this)[I]);
    llvm::sort(Union);
    Union.erase(llvm::unique(Union), Union.end());
    if (Union.size() > Max)
      return std::nullopt;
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
  /// As UnsafetyScoreResult::SignedOverflowDefined and ExtractionConfigs.
  unsigned SignedOverflowDefined = 0;
  std::map<std::string, unsigned> ExtractionConfigs;
  /// The declarations charges trust unchecked, each the first by path where
  /// a contributor sees it (UnsafetyScoreEntitySummary::TrustedDeclarations),
  /// with At.File an index into Files.
  std::map<EntityId, TrustedDeclaration> Trusted;
};

/// Orders the declarations charges trust by where they are declared (first
/// by path), then by entity, so that merging copies trusting different ones
/// keeps the same whatever the link order.
struct TrustOrder {
  const UnsafetyScoreGraphResult &Graph;

  std::optional<DeclarationLocation> placeOf(EntityId Id) const {
    if (auto It = Graph.Trusted.find(Id); It != Graph.Trusted.end())
      return It->second.At;
    auto F = llvm::lower_bound(
        Graph.Functions, Id,
        [](const Function &F, EntityId Id) { return F.Id < Id; });
    if (F != Graph.Functions.end() && F->Id == Id)
      return F->OwnerInvariant;
    return std::nullopt;
  }
  bool operator()(EntityId L, EntityId R) const {
    return std::pair(placeOf(L), L) < std::pair(placeOf(R), R);
  }
};

void mergeBody(ChargedObligation &Into, const ChargedObligation &From,
               const TrustOrder &Order) {
  Mechanism IntoBy = Into.By;
  Into.Reported = mergeReported(Into.By, Into.Conditional, Into.Reported,
                                From.By, From.Conditional, From.Reported);
  mergeVerdict(Into.By, Into.Conditional, From.By, From.Conditional);
  Into.Trusts =
      mergeTrusts(Into.By, IntoBy, Into.Trusts, From.By, From.Trusts, Order);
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
      Charges[I].Owners = *Owners.unite(Sets);
    if (Out != I)
      Charges[Out] = std::move(Charges[I]);
    ++Out;
    I = J;
  }
  Charges.resize(Out);
}

/// \returns the parameters of the definition \p D declared `noescape`
/// whose annotation is trusted (UnsafetyScoreModel.md, Annotations).
llvm::SmallVector<unsigned, 2>
getTrustedNoEscape(const std::optional<FunctionDefinition> &D) {
  llvm::SmallVector<unsigned, 2> Params;
  if (D)
    for (const CheckedAnnotation &A : D->Annotations)
      if (A.Kind == AnnotationKind::NoEscape && A.Trusted)
        Params.push_back(A.Param);
  return Params;
}

/// \returns whether the definition \p D is that of a boundary function of
/// the extraction configuration (AnnotationKind::Boundary).
bool isBoundary(const std::optional<FunctionDefinition> &D) {
  return D && llvm::any_of(D->Annotations, [](const CheckedAnnotation &A) {
           return A.Kind == AnnotationKind::Boundary;
         });
}

/// Charges in the body the Escape obligation \p O, if its function exports
/// it as the very value of a parameter declared `noescape` whose annotation
/// is trusted (\p NoEscape): it promises the callers that it does not
/// escape, so the function is charged its escapes. What it points to, or is
/// computed from it (an Opaque export), is not what the annotation covers.
void chargeTrustedNoEscape(Obligation &O, llvm::ArrayRef<unsigned> NoEscape) {
  if (O.By != Mechanism::Exported || O.Category != ObligationCategory::Escape ||
      O.Export != ExportKind::Argument ||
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
  for (const TranslationUnitFacts *TU : TranslationUnits) {
    ++RootSets[TU->SystemRoots];
    R.SignedOverflowDefined += TU->SignedOverflowDefined;
    if (!TU->ExtractionConfig.empty())
      ++R.ExtractionConfigs[TU->ExtractionConfig];
  }
  for (auto &[Roots, Count] : RootSets)
    R.SystemRoots.push_back({Roots, Count});

  std::vector<unsigned> FileMap;
  // The owner classes defined where a report can locate them: trusting any
  // other class (one no translation unit scores) decides nothing.
  llvm::DenseSet<EntityId> OwnerClasses;
  // The functions whose definition charges its returns for the non-null
  // result it declares: trusting that result decides nothing to list.
  llvm::DenseSet<EntityId> NonNullReturns;
  for (const auto &[Id, S] : Summaries) {
    if (S->OwnerInvariant)
      OwnerClasses.insert(Id);
    if (S->Definition && S->Definition->NonNullReturn)
      NonNullReturns.insert(Id);
  }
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
    for (Obligation O : S->Obligations) {
      if (O.Category == ObligationCategory::Null &&
          O.By == Mechanism::UncheckedAnnotation && O.Trusts &&
          NonNullReturns.contains(*O.Trusts))
        continue;
      chargeTrustedNoEscape(O, NoEscape);
      std::optional<ExportCounts::Slot> Slot =
          O.By == Mechanism::Exported
              ? ExportCounts::getSlot(O.Category, O.Export)
              : std::nullopt;
      if (Slot) {
        ++F.Own[*O.Param][*Slot];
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
      C.Reported = O.Reported;
      C.Owners = Owner;
      R.Body.push_back(std::move(C));
    }
    // What summary files count of the exports (the located ones are
    // counted above).
    for (const auto &[Param, Row] : S->ExportedFor)
      F.Own[Param].add(Row);
    for (const CallSite &C : S->Calls) {
      F.Calls.push_back(
          Call{C.Kind, C.Callee,
               Locate(C.File, C.Line, C.Column, C.Expansion, C.Ordinal),
               C.Arguments});
    }
    llvm::append_range(R.AddressTaken, S->AddressTaken);
  }
  // Trusting a class or a declaration no summary locates decides nothing.
  for (ChargedObligation &C : R.Body)
    if (C.Trusts &&
        (C.By == Mechanism::OwnerInvariant ? !OwnerClasses.contains(*C.Trusts)
                                           : !R.Trusted.count(*C.Trusts))) {
      C.By = Mechanism::None;
      C.Conditional.clear();
      C.Trusts.reset();
    }
  for (Function &F : R.Functions)
    for (Call &C : F.Calls)
      for (CallArgument &A : C.Arguments)
        if (A.NoEscape && !R.Trusted.count(*A.NoEscape))
          A.NoEscape.reset();
  EntitySets Unions(&R.Owners);
  TrustOrder Order{R};
  sortAndMerge(R.Body, Unions,
               [&](ChargedObligation &Into, const ChargedObligation &From) {
                 mergeBody(Into, From, Order);
               });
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
    /// The functions with a summary it is charged: those it may call; for a
    /// virtual call, every method of the family with a summary, which it is
    /// charged the per-slot maximum of (see propagate).
    llvm::SmallVector<unsigned, 1> Functions;
    /// The boundary functions it may call (AnnotationKind::Boundary), which
    /// are not in Functions: the call charges and brings nothing of them.
    llvm::SmallVector<unsigned, 1> Boundaries;
    /// For a virtual call, the override family.
    std::optional<EntityId> Family;
  };

  /// An edge of the parameter graph: the argument of a call forwards the
  /// parameter of the source node to that of \c To, deciding its Lifetime
  /// and Escape Argument and Into exports or not; or the source node is that
  /// of a parameter of an override family, and \c To that of a method.
  using Slots = std::bitset<ExportCounts::NumSlots>;
  struct Edge {
    unsigned To;
    bool LifetimeDecided = false;
    bool EscapeDecided = false;
    bool IntoDecided = false;
    /// Lifetime safety credits the argument (Mechanism::LifetimeSafety): it
    /// decides the Lifetime Argument exports only if the analysis vouches
    /// for the callee, which propagate computes before it needs it.
    bool LifetimeSafety = false;
    /// How the argument forwards the parameter of the source node, as
    /// ExportCounts::getForwardedSlot takes it: from the caller's `this`,
    /// only computed from it (CallArgument::ForwardsOpaque), maybe another
    /// value too (ForwardsMixed), or among others (ForwardsAlso).
    bool FromObject = false;
    bool ToObject = false;
    bool Opaque = false;
    bool Mixed = false;
    bool Also = false;
    /// The slots of what \c To exports that the edge brings as they are,
    /// but for Mixed renaming the Opaque ones. Whether the argument decides
    /// one instead is up to propagate.
    Slots Brings = Slots().set();

    std::optional<ExportCounts::Slot> forwarded(ExportCounts::Slot S,
                                                bool WithMixed = true) const {
      return ExportCounts::getForwardedSlot(
          S, FromObject ? ImplicitObjectParam : 0,
          ToObject ? ImplicitObjectParam : 0, Opaque, WithMixed && Mixed, Also);
    }
    void setBrings() {
      for (unsigned I = 0; I < ExportCounts::NumSlots; ++I)
        Brings[I] = forwarded(ExportCounts::Slot(I), /*WithMixed=*/false) ==
                    ExportCounts::Slot(I);
    }
  };

  enum class Fallback { None, Dead, Body, Api };

  void resolveCalls();
  void findFallbacks();
  /// Together, compute what each parameter exports and brings, for the calls as
  /// Targets charges them.
  void buildParameterGraph();
  /// Groups the nodes of the parameters of an expanded pack
  /// (FunctionDefinition::PackSize), and of the parameters of a caller that
  /// one call forwards into one group.
  void findPacks();
  void propagate();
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

  unsigned newNode() {
    Pack.push_back(Own.size());
    IsView.push_back(false);
    Own.emplace_back();
    Edges.emplace_back();
    OwnVouched.push_back(true);
    IsFamily.push_back(false);
    NodeFunction.emplace_back();
    return Own.size() - 1;
  }

  unsigned paramNode(unsigned Fn, unsigned Param) {
    auto [It, Inserted] = ParamNodes.try_emplace({Fn, Param}, 0);
    if (Inserted) {
      It->second = newNode();
      NodeFunction[It->second] = Fn;
      const std::optional<FunctionDefinition> &D =
          Graph.Functions[Fn].Definition;
      OwnVouched[It->second] = D && D->LifetimeVouched;
    }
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

  /// Gives \p Charge the roots of the node \p Node, which its counts are.
  void setRoots(ChargedObligation &Charge, unsigned Node) const {
    for (auto [I, S] : llvm::enumerate(RootedSlots))
      Charge.Roots[I] =
          Rows[Node][S] ? NodeRoots[Node][I] : std::optional<unsigned>();
  }

  void mergeCharge(ChargedObligation &Into, const ChargedObligation &From);

  unsigned packOf(unsigned Node) {
    while (Pack[Node] != Node)
      Node = Pack[Node] = Pack[Pack[Node]];
    return Node;
  }
  /// \returns whether \p A and \p B were in different groups.
  bool unitePacks(unsigned A, unsigned B) {
    A = packOf(A);
    B = packOf(B);
    if (A == B)
      return false;
    Pack[std::max(A, B)] = std::min(A, B);
    return true;
  }

  /// The obligations of RootedSlots already charged for each group of
  /// parameter nodes (Pack) by one call, or one fallback.
  using PacksCharged =
      llvm::SmallDenseMap<unsigned, std::array<bool, NumRootedSlots>, 4>;
  /// Drops from \p Row, what the parameter node \p Node brings, the
  /// obligations of RootedSlots another parameter of its group brought:
  /// one value passed element by element costs one cast.
  void dropCharged(ExportCounts &Row, unsigned Node, PacksCharged &Charged) {
    if (!NodeFunction[Node])
      return;
    std::array<bool, NumRootedSlots> &Done = Charged[packOf(Node)];
    for (auto [I, S] : llvm::enumerate(RootedSlots))
      if (Row[S] && std::exchange(Done[I], true))
        Row[S] = 0;
  }

  const UnsafetyScoreGraphResult &Graph;
  const VirtualMethodFamilyAnalysisResult &Families;

  llvm::DenseMap<EntityId, unsigned> FunctionIndex;
  /// Indexed like Graph.Functions, then like their calls.
  std::vector<std::vector<Target>> Targets;
  std::vector<Fallback> Fallbacks;
  /// The methods of each override family that have a summary.
  std::map<EntityId, llvm::SmallVector<unsigned, 2>> Members;

  std::map<std::pair<unsigned, unsigned>, unsigned> ParamNodes;
  /// The node of each parameter of an override family that a virtual call
  /// is charged: its edges reach that parameter of each method, and its row
  /// is the per-slot maximum of theirs (see propagate).
  std::map<std::pair<EntityId, unsigned>, unsigned> FamilyNodes;
  /// The nodes of what a callee that is not known may do with a pointer
  /// (one Lifetime, Bounds and Escape obligation) and a reference (an Escape
  /// obligation), by UnknownArgument.
  std::array<unsigned, 3> UnknownNodes = {};
  /// The sets of owners, those of the graph first.
  EntitySets Owners;
  /// What each node of the parameter graph exports itself, and its edges.
  std::vector<ExportCounts> Own;
  std::vector<std::vector<Edge>> Edges;
  /// The group of each node: a node of it, the lowest at its root (packOf).
  std::vector<unsigned> Pack;
  /// Whether each node is that of a view parameter (passed by value) a call
  /// forwards (CallArgument::ForwardsView): the view knows its extent, so
  /// keeping what is computed from it in bounds is its function's doing.
  /// Its Bounds exports are charged once, at the function's definition
  /// (chargeFallbacks), not at its calls nor to its callers.
  std::vector<bool> IsView;
  /// Whether each node is one of FamilyNodes.
  std::vector<bool> IsFamily;
  /// The function of each node of a parameter, none for the others.
  std::vector<std::optional<unsigned>> NodeFunction;
  /// Once propagated, for each node and each of RootedSlots it brings, the
  /// set in Owners of its roots (ChargedObligation::Roots), none if they
  /// are not all known or too many.
  std::vector<std::array<std::optional<unsigned>, NumRootedSlots>> NodeRoots;
  /// For each node, whether the lifetime safety analysis vouches for its
  /// function (FunctionDefinition::LifetimeVouched; a callee that is not
  /// known is), and, once propagated, for every function the Lifetime
  /// Argument exports it brings come from: only then does what lifetime
  /// safety credits of an argument decide them.
  std::vector<bool> OwnVouched;
  std::vector<bool> Vouched;
  /// The counts of the charges: first those of the nodes, once propagated.
  std::vector<ExportCounts> Rows;
  std::vector<ChargedObligation> Charges;
};

std::optional<unsigned> Charger::calleeNode(const Target &T, unsigned Param) {
  if (T.Family) {
    if (auto It = FamilyNodes.find({*T.Family, Param}); It != FamilyNodes.end())
      return It->second;
    return std::nullopt;
  }
  assert(T.Functions.size() == 1 && "a direct call is charged one function");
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
  switch (Into.Origin) {
  case ChargeOrigin::Body:
    mergeBody(Into, From, TrustOrder{Graph});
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
  // A slot is charged if a copy charges it, with the worse verdict of the
  // copies that do: what decides a slot without exports says nothing.
  ExportCounts Mine = Rows[Into.Counts];
  ExportCounts Theirs = Rows[From.Counts];
  ExportCounts Row;
  for (unsigned S = 0; S < ExportCounts::NumSlots; ++S)
    Row.Counts[S] = std::max(Mine.Counts[S], Theirs.Counts[S]);
  if (Into.Origin == ChargeOrigin::Call) {
    ChargedObligation Other = From;
    // Gives the copy without exports in \p Slots the verdict \p Fields of
    // the other.
    auto Adopt = [&](std::initializer_list<ExportCounts::Slot> Slots,
                     auto... Fields) {
      auto Has = [&](const ExportCounts &R) {
        return llvm::any_of(Slots, [&](ExportCounts::Slot S) { return R[S]; });
      };
      auto Copy = [&](ChargedObligation &To, const ChargedObligation &From) {
        ((To.*Fields = From.*Fields), ...);
      };
      if (!Has(Mine))
        Copy(Into, Other);
      else if (!Has(Theirs))
        Copy(Other, Into);
    };
    Adopt({ExportCounts::LifetimeArgument}, &ChargedObligation::LifetimeBy,
          &ChargedObligation::Conditional);
    Adopt({ExportCounts::EscapeArgument}, &ChargedObligation::EscapeBy,
          &ChargedObligation::Trusts);
    Adopt({ExportCounts::EscapeInto}, &ChargedObligation::IntoBy);
    Adopt({ExportCounts::LifetimeOpaque, ExportCounts::EscapeOpaque},
          &ChargedObligation::OpaqueBy);
    mergeVerdict(Into.LifetimeBy, Into.Conditional, Other.LifetimeBy,
                 Other.Conditional);
    std::vector<ConditionalVerdict> None;
    Mechanism IntoEscapeBy = Into.EscapeBy;
    mergeVerdict(Into.EscapeBy, None, Other.EscapeBy, None);
    Into.Trusts = mergeTrusts(Into.EscapeBy, IntoEscapeBy, Into.Trusts,
                              Other.EscapeBy, Other.Trusts, TrustOrder{Graph});
    mergeVerdict(Into.IntoBy, None, Other.IntoBy, None);
    mergeVerdict(Into.OpaqueBy, None, Other.OpaqueBy, None);
  }
  // The roots of both copies of a slot, if both are known.
  for (auto [I, S] : llvm::enumerate(RootedSlots)) {
    if (!Theirs[S])
      continue;
    if (!Mine[S]) {
      Into.Roots[I] = From.Roots[I];
      continue;
    }
    if (!Into.Roots[I] || !From.Roots[I]) {
      Into.Roots[I].reset();
      continue;
    }
    if (*Into.Roots[I] != *From.Roots[I])
      Into.Roots[I] = Owners.unite({*Into.Roots[I], *From.Roots[I]}, MaxRoots);
  }
  Row.foldMixed();
  Into.Counts = addRow(Row);
}

void Charger::run(UnsafetyScoreResult &Out) {
  for (auto [I, F] : llvm::enumerate(Graph.Functions))
    FunctionIndex[F.Id] = I;
  resolveCalls();
  findFallbacks();
  buildParameterGraph();
  findPacks();
  propagate();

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
  // Only the slots a charge pays have roots.
  for (ChargedObligation &C : Charges)
    if (HasCounts(C))
      for (auto [I, S] : llvm::enumerate(RootedSlots))
        if (!Rows[C.Counts][S] || !paysSlot(C, S))
          C.Roots[I].reset();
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

  // Likewise, the sets of owners and roots, each copied once.
  std::vector<unsigned> Used;
  for (const ChargedObligation &C : Charges) {
    if (C.Owners)
      Used.push_back(*C.Owners);
    for (std::optional<unsigned> Set : C.Roots)
      if (Set)
        Used.push_back(*Set);
  }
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
  for (ChargedObligation &C : Charges) {
    if (C.Owners)
      C.Owners = NewIndex.lookup(*C.Owners);
    for (std::optional<unsigned> &Set : C.Roots)
      if (Set)
        Set = NewIndex.lookup(*Set);
  }

  // The names of the entities the charges refer to.
  llvm::DenseSet<EntityId> Referred;
  for (const std::vector<EntityId> &Set : OwnerTable)
    Referred.insert(Set.begin(), Set.end());
  for (const ChargedObligation &C : Charges)
    for (std::optional<EntityId> Id : {C.Callee, C.Trusts})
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
    if (C.Trusts && (trustsDeclaration(C.By) ||
                     C.EscapeBy == Mechanism::UncheckedAnnotation))
      TrustedUnchecked.insert(*C.Trusts);
  for (EntityId Id : Referred) {
    std::optional<ChargedEntity> E;
    if (auto It = FunctionIndex.find(Id); It != FunctionIndex.end()) {
      const Function &F = Graph.Functions[It->second];
      // Named by reports, from the USR. Its file is that of its definition,
      // or else the first its summary refers to (a global variable's).
      std::optional<unsigned> File = F.FirstFile;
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
  Out.SignedOverflowDefined = Graph.SignedOverflowDefined;
  Out.ExtractionConfigs = Graph.ExtractionConfigs;
  Out.Counts = std::move(Table);
  Out.Owners = std::move(OwnerTable);
  Out.Charges = std::move(Charges);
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
      if (C.Kind == CallKind::Indirect || C.Kind == CallKind::Message) {
        T.Indirect = C.Kind == CallKind::Indirect;
        T.Unknown = true;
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
        // A boundary function is charged what it exports once, at its
        // definition (findFallbacks): its calls charge and bring nothing.
        for (unsigned Method : It->second)
          (isBoundary(Graph.Functions[Method].Definition) ? T.Boundaries
                                                          : T.Functions)
              .push_back(Method);
        if (!T.Functions.empty())
          T.Family = Family->second;
        continue;
      }
      if (auto It = FunctionIndex.find(*C.Callee); It != FunctionIndex.end()) {
        if (isBoundary(Graph.Functions[It->second].Definition)) {
          T.Boundaries.push_back(It->second);
          continue;
        }
        T.Functions.push_back(It->second);
      }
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
    for (const Target &T : Targets[Caller]) {
      llvm::append_range(Callees[Caller], T.Functions);
      llvm::append_range(Callees[Caller], T.Boundaries);
    }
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

  auto VisibilityOf = [&](const Function &F) {
    return F.Definition ? F.Definition->Vis : FunctionVisibility::External;
  };
  // A component is entered too through a function that may be called from
  // elsewhere, but for an exported boundary function alone (charged as API).
  for (size_t Fn = 0; Fn < N; ++Fn) {
    const Function &F = Graph.Functions[Fn];
    if (AddressTaken.contains(F.Id) ||
        (VisibilityOf(F) == FunctionVisibility::External &&
         !isBoundary(F.Definition)))
      Entered[Of[Fn]] = true;
  }

  Fallbacks.assign(N, Fallback::None);
  for (size_t Fn = 0; Fn < N; ++Fn) {
    const Function &F = Graph.Functions[Fn];
    FunctionVisibility Vis = VisibilityOf(F);
    // A boundary function is charged what it exports at its definition if
    // it is called (its calls charge nothing).
    if (AddressTaken.contains(F.Id) ||
        (isBoundary(F.Definition) && Entered[Of[Fn]]))
      Fallbacks[Fn] = Fallback::Body;
    else if (Vis == FunctionVisibility::External)
      Fallbacks[Fn] = Fallback::Api;
    else if (!Entered[Of[Fn]])
      Fallbacks[Fn] = Fallback::Dead;
  }
}

void Charger::buildParameterGraph() {
  for (auto [Fn, F] : llvm::enumerate(Graph.Functions))
    for (const auto &[Param, Counts] : F.Own) {
      unsigned Node = paramNode(Fn, Param);
      Own[Node] = Counts;
    }
  // What a callee that is not known may do with what an argument passes.
  for (UnknownArgument K :
       {UnknownArgument::Pointer, UnknownArgument::Reference,
        UnknownArgument::Object}) {
    unsigned Node = UnknownNodes[static_cast<unsigned>(K)] = newNode();
    Own[Node][ExportCounts::EscapeArgument] = 1;
    if (K != UnknownArgument::Reference)
      Own[Node][ExportCounts::LifetimeArgument] = 1;
    if (K == UnknownArgument::Pointer)
      Own[Node][ExportCounts::Bounds] = 1;
  }
  // A parameter may export nothing itself yet forward to another call.
  for (auto [Fn, F] : llvm::enumerate(Graph.Functions))
    for (auto [C, T] : llvm::zip_equal(F.Calls, Targets[Fn]))
      for (const CallArgument &A : C.Arguments) {
        if (!A.Forwards)
          continue;
        if (A.ForwardsView)
          IsView[paramNode(Fn, *A.Forwards)] = true;
        if (unknownNode(T, A)) {
          paramNode(Fn, *A.Forwards);
          for (unsigned P : A.ForwardsAlso)
            paramNode(Fn, P);
        } else if (!T.Unknown && !T.Functions.empty()) {
          paramNode(Fn, *A.Forwards);
          for (unsigned P : A.ForwardsAlso)
            paramNode(Fn, P);
          for (unsigned Callee : T.Functions)
            paramNode(Callee, A.Param);
        }
      }
  // The parameters of the override families a virtual call is charged, each
  // reaching that parameter of every method.
  for (const std::vector<Target> &Calls : Targets)
    for (const Target &T : Calls) {
      if (!T.Family)
        continue;
      for (unsigned Param : calleeParams(T)) {
        auto [It, Inserted] = FamilyNodes.try_emplace({*T.Family, Param}, 0);
        if (!Inserted)
          continue;
        unsigned Node = It->second = newNode();
        IsFamily[Node] = true;
        for (unsigned Method : T.Functions)
          if (auto M = ParamNodes.find({Method, Param}); M != ParamNodes.end())
            Edges[Node].push_back({M->second});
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
        Edge E{*To,
               A.Lifetime == Mechanism::StaticStorage ||
                   A.Lifetime == Mechanism::WebKitBorrow ||
                   A.Lifetime == Mechanism::ObjCArc,
               EscapeBy != Mechanism::None ||
                   (!A.ForwardsOpaque && keepsEscapes(Fn, *A.Forwards)),
               A.Into != Mechanism::None,
               A.Lifetime == Mechanism::LifetimeSafety,
               *A.Forwards == ImplicitObjectParam,
               A.Param == ImplicitObjectParam,
               A.ForwardsOpaque,
               A.ForwardsMixed};
        E.setBrings();
        // A view parameter's Bounds exports are its function's (IsView).
        if (IsView[*To])
          E.Brings[ExportCounts::Bounds] = false;
        Edges[From].push_back(E);
        // The other parameters the argument may be computed from take its
        // Lifetime and Escape exports.
        for (unsigned P : A.ForwardsAlso) {
          E.FromObject = P == ImplicitObjectParam;
          E.Also = true;
          E.setBrings();
          Edges[paramNode(Fn, P)].push_back(E);
        }
      }
    }
  }
}

void Charger::findPacks() {
  for (auto [Fn, F] : llvm::enumerate(Graph.Functions)) {
    if (!F.Definition || !F.Definition->PackSize)
      continue;
    std::optional<unsigned> First;
    for (unsigned P = F.Definition->PackBegin, E = P + F.Definition->PackSize;
         P < E; ++P)
      if (auto It = ParamNodes.find({Fn, P}); It != ParamNodes.end()) {
        if (First)
          unitePacks(*First, It->second);
        else
          First = It->second;
      }
  }
  // Until no call forwards two parameters into one group that are not in
  // one.
  for (bool Changed = true; Changed;) {
    Changed = false;
    for (auto [Fn, F] : llvm::enumerate(Graph.Functions))
      for (auto [C, T] : llvm::zip_equal(F.Calls, Targets[Fn])) {
        if (T.Unknown || T.Family || T.Functions.size() != 1)
          continue;
        llvm::SmallDenseMap<unsigned, unsigned, 4> Forwarder;
        for (const CallArgument &A : C.Arguments) {
          if (!A.Forwards || *A.Forwards == ImplicitObjectParam ||
              A.Param == ImplicitObjectParam)
            continue;
          std::optional<unsigned> To = calleeNode(T, A.Param);
          if (!To)
            continue;
          unsigned From = paramNode(Fn, *A.Forwards);
          auto [It, Inserted] = Forwarder.try_emplace(packOf(*To), From);
          if (!Inserted)
            Changed |= unitePacks(It->second, From);
        }
      }
  }
}

void Charger::propagate() {
  // Each slot propagates over the edges that bring it as it is and whose
  // argument does not decide it. An edge may also bring an export of
  // another slot as one of this (Edge::forwarded: an Argument export as an
  // Opaque one, an Opaque one as a Mixed one); those slots come first, so
  // they are done, inside a component too.
  const ExportCounts::Slot Order[] = {ExportCounts::LifetimeArgument,
                                      ExportCounts::EscapeArgument,
                                      ExportCounts::EscapeInto,
                                      ExportCounts::LifetimeOpaque,
                                      ExportCounts::EscapeOpaque,
                                      ExportCounts::LifetimeMixed,
                                      ExportCounts::EscapeMixed,
                                      ExportCounts::Bounds,
                                      ExportCounts::Cast,
                                      ExportCounts::Union};
  // Whether the argument of the edge \p E decides the slot \p S, but for
  // what lifetime safety credits (see LifetimeDecidedBy).
  auto Decides = [](const Edge &E, ExportCounts::Slot S) {
    return S == ExportCounts::LifetimeArgument ? E.LifetimeDecided
           : S == ExportCounts::EscapeArgument ? E.EscapeDecided
           : S == ExportCounts::EscapeInto     ? E.IntoDecided
                                               : false;
  };
  Rows.assign(Own.size(), ExportCounts());
  NodeRoots.assign(Own.size(), {});
  Vouched = OwnVouched;
  std::vector<std::vector<unsigned>> Successors(Own.size());
  std::vector<std::vector<const Edge *>> Taken(Own.size());
  std::vector<unsigned> Of;
  for (ExportCounts::Slot T : Order) {
    for (size_t N = 0; N < Own.size(); ++N) {
      Successors[N].clear();
      Taken[N].clear();
      for (const Edge &E : Edges[N])
        if (E.Brings[T] && !Decides(E, T)) {
          Successors[N].push_back(E.To);
          Taken[N].push_back(&E);
        }
    }
    bool LifetimeClass = T == ExportCounts::LifetimeArgument;
    // Whether the argument of the edge \p E decides the Lifetime Argument
    // exports of the node it reaches, once that is done.
    auto LifetimeDecidedBy = [&](const Edge &E) {
      return E.LifetimeDecided || (E.LifetimeSafety && Vouched[E.To]);
    };
    // Whether the argument of the edge \p E decides the exports of the slot
    // \p S of the node it reaches.
    auto DecidedBy = [&](const Edge &E, ExportCounts::Slot S) {
      return S == ExportCounts::LifetimeArgument ? LifetimeDecidedBy(E)
                                                 : Decides(E, S);
    };
    // Gives each node of Component, one inlined body, what all of them
    // export and what all the edges leaving it bring: what the calls bring,
    // and, for the node of a parameter of an override family, what the
    // methods outside the component bring; then at most one.
    auto Sum = [&](llvm::ArrayRef<unsigned> Component) {
      bool Total = false;
      bool AllVouched = true;
      // The roots, and whether some are not known.
      std::optional<unsigned> Rooted = getRootedSlot(T);
      llvm::SmallVector<unsigned, 4> Roots;
      bool Unrooted = false;
      auto AddRoots = [&](std::optional<unsigned> Set) {
        if (!Rooted)
          return;
        if (Set)
          Roots.push_back(*Set);
        else
          Unrooted = true;
      };
      unsigned C = Of[Component.front()];
      for (unsigned N : Component) {
        // The set of a function alone has its index (Graph.Owners).
        if (Own[N][T]) {
          Total = true;
          AddRoots(NodeFunction[N]);
        }
        AllVouched &= OwnVouched[N];
        for (const Edge *E : Taken[N]) {
          bool Inside = Of[E->To] == C;
          if (!Inside && LifetimeClass && LifetimeDecidedBy(*E))
            continue;
          const ExportCounts &To = Rows[E->To];
          if (!Inside) {
            if (Rooted && To[T] && E->Brings[T])
              AddRoots(NodeRoots[E->To][*Rooted]);
            // A callee that brings no Lifetime Argument export needs
            // nothing.
            AllVouched &= Vouched[E->To] || !To[ExportCounts::LifetimeArgument];
          }
          if (IsFamily[N]) {
            Total |= !Inside && To[T];
            continue;
          }
          // Inside the component, only what the edge brings of the slots
          // that are done.
          for (unsigned I = 0; I < ExportCounts::NumSlots; ++I) {
            auto S = ExportCounts::Slot(I);
            if (To[S] && (!Inside || S != T) && E->forwarded(S) == T &&
                !DecidedBy(*E, S))
              Total = true;
          }
        }
      }
      for (unsigned N : Component) {
        // At most one obligation in each slot (ExportCounts::capPerSlot).
        Rows[N][T] = Total;
        Rows[N].foldMixed();
        if (LifetimeClass)
          Vouched[N] = AllVouched || !Total;
      }
      if (!Total || Unrooted || Roots.empty())
        return;
      llvm::sort(Roots);
      Roots.erase(llvm::unique(Roots), Roots.end());
      std::optional<unsigned> Set = Owners.unite(Roots, MaxRoots);
      for (unsigned N : Component)
        NodeRoots[N][*Rooted] = Set;
    };
    // Callees first, so every edge leaving a component reaches a component
    // that is done. A component is one inlined body; one through a virtual
    // call (a method calling its own family, a decorator, a composite) too,
    // as a direct recursion is: each of its nodes, the families' among
    // them, gets what its own methods export once, and the worst of the
    // other methods of each family.
    for (const std::vector<unsigned> &Component : findSCCs(Successors, Of))
      Sum(Component);
  }
}

void Charger::chargeCalls() {
  // Charges what the node \p Node exports for the argument of \p Charge,
  // which says what the argument knows: what it decides, and the rest unless
  // the argument forwards a parameter of the caller \p Fn, whose it is
  // (as Opaque exports if \p Opaque, CallArgument::ForwardsOpaque).
  PacksCharged Charged;
  auto ChargeArgument = [&](unsigned Fn, ChargedObligation Charge,
                            unsigned Node, bool Opaque) {
    // What lifetime safety credits of the argument decides nothing for a
    // callee it does not vouch for (or that brings exports of one); the
    // conditional mechanisms then may. Otherwise they are not consulted.
    if (Charge.LifetimeBy == Mechanism::LifetimeSafety && !Vouched[Node])
      Charge.LifetimeBy = Mechanism::None;
    if (Charge.LifetimeBy != Mechanism::None)
      Charge.Conditional.clear();
    ExportCounts Row = Rows[Node];
    if (Charge.Forwards == ImplicitObjectParam) {
      // The caller's `this` only takes the exports that
      // ExportCounts::isForObject (see propagate), and a part of the object
      // (\p Opaque, `&m_x`) only the escapes into it: the others are
      // charged here, but for the lifetime of `this` itself passed to a
      // parameter (`helper(this)`, `helper(*this)`, `helper(&m_x)`), which
      // is charged where the callers name the object, as a dereference of
      // `this` is not charged.
      for (unsigned I = 0; I < ExportCounts::NumSlots; ++I)
        if (ExportCounts::getForwardedSlot(ExportCounts::Slot(I),
                                           ImplicitObjectParam,
                                           Charge.Param.value_or(0), Opaque,
                                           /*Mixed=*/false, /*Also=*/false))
          Row.Counts[I] = 0;
      if (Charge.Param != ImplicitObjectParam)
        Row[ExportCounts::LifetimeArgument] = 0;
      Charge.Forwards = std::nullopt;
    } else if (Charge.Forwards && !Opaque &&
               keepsEscapes(Fn, *Charge.Forwards)) {
      // The caller's trusted `noescape` parameter does not take what
      // escapes through the callee (see buildParameterGraph): it is charged
      // here, as in the caller's body, with what the argument decides. The
      // rest is the caller's.
      Row = ExportCounts();
      for (ExportCounts::Slot S :
           {ExportCounts::EscapeArgument, ExportCounts::LifetimeArgument,
            ExportCounts::EscapeInto})
        if (S == ExportCounts::EscapeArgument || paysSlot(Charge, S))
          Row[S] = Rows[Node][S];
      Charge.Forwards = std::nullopt;
    }
    // A view parameter's Bounds exports are its function's (IsView).
    if (IsView[Node])
      Row[ExportCounts::Bounds] = 0;
    if (!Charge.Forwards)
      dropCharged(Row, Node, Charged);
    if (Row.empty())
      return;
    // Nor does what decides Into exports where there are none (what a
    // callee that is not known may do has none); nor, for an argument
    // forwarding nothing, what decides other exports where there are none,
    // which the extractor drops (dropCallsCarryingNothing).
    if (!Row[ExportCounts::EscapeInto])
      Charge.IntoBy = Mechanism::None;
    if (!Row[ExportCounts::LifetimeOpaque] && !Row[ExportCounts::EscapeOpaque])
      Charge.OpaqueBy = Mechanism::None;
    if (!Charge.Forwards && !Row[ExportCounts::LifetimeArgument]) {
      Charge.LifetimeBy = Mechanism::None;
      Charge.Conditional.clear();
    }
    if (!Charge.Forwards && !Row[ExportCounts::EscapeArgument]) {
      Charge.EscapeBy = Mechanism::None;
      Charge.Trusts = std::nullopt;
    }
    // What a forwarding argument does not decide is its caller's.
    if (Charge.Forwards && Charge.LifetimeBy == Mechanism::None &&
        Charge.EscapeBy == Mechanism::None &&
        Charge.IntoBy == Mechanism::None && Charge.OpaqueBy == Mechanism::None)
      return;
    Charge.Counts = Row == Rows[Node] ? Node : addRow(Row);
    setRoots(Charge, Node);
    Charges.push_back(std::move(Charge));
  };
  auto Knows = [](ChargedObligation &Charge, const CallArgument &A) {
    Charge.LifetimeBy = A.Lifetime;
    Charge.Conditional = A.Conditional;
    Charge.EscapeBy = A.Escape;
    Charge.IntoBy = A.Into;
    Charge.OpaqueBy = A.Opaque;
    Charge.Forwards = A.Forwards;
  };
  for (auto [Fn, F] : llvm::enumerate(Graph.Functions)) {
    for (auto [C, T] : llvm::zip_equal(F.Calls, Targets[Fn])) {
      Charged.clear();
      ChargedObligation Call;
      Call.Origin = ChargeOrigin::Call;
      Call.At = C.At;
      Call.Callee = C.Callee;
      Call.Owners = Fn;
      if (T.Indirect) {
        ChargedObligation Charge = Call;
        Charge.Origin = ChargeOrigin::IndirectCall;
        Charges.push_back(std::move(Charge));
      }
      // What any callee may do with what each argument passes.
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
  // A fallback is that of a definition: the specializations of a template
  // (or of a lambda in one), and the copies of a function local to its
  // translation unit in a header (one entity per translation unit including
  // it), are one function, charged once at their definition, with the
  // per-slot maximum of what each brings (mergeCharge), owned by all. The
  // Bounds exports of a view parameter (IsView) are charged there too,
  // whatever its fallback, as in its body.
  for (auto [Fn, F] : llvm::enumerate(Graph.Functions)) {
    std::optional<ChargeOrigin> Origin;
    switch (Fallbacks[Fn]) {
    case Fallback::Dead:
      continue;
    case Fallback::None:
      break;
    case Fallback::Body:
      Origin = ChargeOrigin::BodyFallback;
      break;
    case Fallback::Api:
      Origin = ChargeOrigin::ApiFallback;
      break;
    }
    ChargedObligation Charge;
    // The set of the function alone (UnsafetyScoreGraphResult::Owners).
    Charge.Owners = Fn;
    // A function without a definition (that has no location) is charged in
    // the first file its summary refers to, keyed by the function.
    if (F.Definition) {
      Charge.At = {F.Definition->File, F.Definition->Line, F.Definition->Column,
                   F.Definition->Expansion, 0};
    } else if (F.FirstFile) {
      Charge.At = {*F.FirstFile, 0, 0, 0, 0};
      Charge.Callee = F.Id;
    } else {
      continue;
    }
    auto Add = [&](ChargeOrigin O, unsigned Param, unsigned Node,
                   const ExportCounts &Row) {
      ChargedObligation ParamCharge = Charge;
      ParamCharge.Origin = O;
      ParamCharge.Param = Param;
      ParamCharge.Counts = Row == Rows[Node] ? Node : addRow(Row);
      setRoots(ParamCharge, Node);
      Charges.push_back(std::move(ParamCharge));
    };
    PacksCharged Charged;
    for (auto It = ParamNodes.lower_bound({Fn, 0});
         It != ParamNodes.end() && It->first.first == Fn; ++It) {
      unsigned Node = It->second;
      ExportCounts Row = Origin ? Rows[Node] : ExportCounts();
      if (IsView[Node] && Origin != ChargeOrigin::BodyFallback) {
        Row[ExportCounts::Bounds] = 0;
        if (Rows[Node][ExportCounts::Bounds]) {
          ExportCounts Bounds;
          Bounds[ExportCounts::Bounds] = Rows[Node][ExportCounts::Bounds];
          Add(ChargeOrigin::BodyFallback, It->first.second, Node, Bounds);
        }
      }
      dropCharged(Row, Node, Charged);
      if (!Row.empty())
        Add(*Origin, It->first.second, Node, Row);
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
