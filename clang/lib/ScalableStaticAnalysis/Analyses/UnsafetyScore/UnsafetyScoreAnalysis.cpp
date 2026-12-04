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
#include "llvm/Support/Debug.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/MathExtras.h"
#include <algorithm>
#include <chrono>
#include <map>
#include <set>
#include <utility>

#define DEBUG_TYPE "unsafety-score"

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

ObligationCategory ExportCounts::getCategory(Slot S) {
  switch (S) {
  case LifetimeArgument:
  case LifetimeOpaque:
    return ObligationCategory::Lifetime;
  case BoundsArgument:
  case BoundsOpaque:
  case BoundsContract:
    return ObligationCategory::Bounds;
  case CastArgument:
  case CastOpaque:
    return ObligationCategory::Cast;
  case UnionArgument:
  case UnionOpaque:
    return ObligationCategory::Union;
  case EscapeArgument:
  case EscapeOpaque:
  case EscapeInto:
    return ObligationCategory::Escape;
  case NullTrusted:
    return ObligationCategory::Null;
  case NumSlots:
    break;
  }
  llvm_unreachable("unknown Slot");
}

ExportKind ExportCounts::getKind(Slot S) {
  switch (S) {
  case LifetimeArgument:
  case BoundsArgument:
  case CastArgument:
  case UnionArgument:
  case EscapeArgument:
  case NullTrusted:
    return ExportKind::Argument;
  case LifetimeOpaque:
  case BoundsOpaque:
  case CastOpaque:
  case UnionOpaque:
  case EscapeOpaque:
    return ExportKind::Opaque;
  case BoundsContract:
    return ExportKind::Contract;
  case EscapeInto:
    return ExportKind::Into;
  case NumSlots:
    break;
  }
  llvm_unreachable("unknown Slot");
}

std::optional<ExportCounts::Slot> ExportCounts::getSlot(ObligationCategory C,
                                                        ExportKind K) {
  bool Argument = K == ExportKind::Argument;
  if (K == ExportKind::Contract)
    return C == ObligationCategory::Bounds ? std::optional(BoundsContract)
                                           : std::nullopt;
  if (K == ExportKind::Into)
    return C == ObligationCategory::Escape ? std::optional(EscapeInto)
                                           : std::nullopt;
  switch (C) {
  case ObligationCategory::Lifetime:
    return Argument ? LifetimeArgument : LifetimeOpaque;
  case ObligationCategory::Bounds:
    return Argument ? BoundsArgument : BoundsOpaque;
  case ObligationCategory::Cast:
    return Argument ? CastArgument : CastOpaque;
  case ObligationCategory::Union:
    return Argument ? UnionArgument : UnionOpaque;
  case ObligationCategory::Escape:
    return Argument ? EscapeArgument : EscapeOpaque;
  default:
    return std::nullopt;
  }
}

llvm::StringRef ExportCounts::getName(Slot S) {
  switch (S) {
  case LifetimeArgument:
    return "lifetime";
  case LifetimeOpaque:
    return "lifetime-opaque";
  case BoundsArgument:
    return "bounds";
  case BoundsOpaque:
    return "bounds-opaque";
  case BoundsContract:
    return "bounds-contract";
  case CastArgument:
    return "cast";
  case CastOpaque:
    return "cast-opaque";
  case UnionArgument:
    return "union";
  case UnionOpaque:
    return "union-opaque";
  case EscapeArgument:
    return "escape";
  case EscapeOpaque:
    return "escape-opaque";
  case EscapeInto:
    return "escape-into";
  case NullTrusted:
    return "null-trusted";
  case NumSlots:
    break;
  }
  llvm_unreachable("unknown Slot");
}

bool ExportCounts::isForObject(Slot S) {
  return S == EscapeInto || isExportedForObject(getCategory(S));
}

bool ExportCounts::empty() const {
  return llvm::all_of(Counts, [](uint64_t N) { return N == 0; });
}

void ExportCounts::add(const ExportCounts &Other) {
  for (unsigned S = 0; S < NumSlots; ++S)
    Counts[S] = llvm::SaturatingAdd(Counts[S], Other.Counts[S]);
}

void UnsafetyScoreResult::forEachPart(
    const ChargedObligation &C,
    llvm::function_ref<void(uint64_t, ObligationCategory, Mechanism,
                            llvm::ArrayRef<ConditionalVerdict>)>
        Fn) const {
  forEachPart(C, [&](const ChargePart &P) {
    Fn(P.Count, P.Category, P.By, P.Conditional);
  });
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
  if (S == ExportCounts::BoundsContract)
    return false;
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
    Fn({1, 1, C.Category, C.By, C.Conditional, std::nullopt});
    return;
  case ChargeOrigin::IndirectCall:
    return;
  case ChargeOrigin::BodyFallback:
  case ChargeOrigin::ApiFallback:
  case ChargeOrigin::Call:
    break;
  }
  const ExportCounts &Row = Counts[C.Counts];
  const ExportCounts &OwnRow = C.Own ? Counts[*C.Own] : Row;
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
    Fn({Row[S], std::min(OwnRow[S], Row[S]), ExportCounts::getCategory(S), By,
        Conditional, S});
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

struct ExportSite;

struct Call {
  CallKind Kind;
  std::optional<EntityId> Callee;
  ChargeLocation At;
  std::vector<CallArgument> Arguments;
  /// CallSite::IfUnresolved: the body obligations, and the exports.
  std::vector<ChargedObligation> UnresolvedBody = {};
  std::vector<ExportSite> UnresolvedExports = {};
};

/// The parameters an export depends on (Obligation::Params), sorted.
using ParamSet = std::vector<unsigned>;
/// Exports that depend on no single parameter, by the parameters they depend
/// on: none for Contract exports.
using NoParamExports = std::map<ParamSet, ExportCounts>;

/// Where an exported obligation of a function is.
struct ExportSite {
  /// Keyed as Function::Own (Param) or Function::NoParam (Params).
  std::optional<unsigned> Param;
  ParamSet Params;
  ExportCounts::Slot Slot;
  ChargeLocation At;

  auto key() const { return std::tie(Param, Params, Slot); }
  bool operator<(const ExportSite &O) const {
    return std::tie(Param, Params, Slot, At) <
           std::tie(O.Param, O.Params, O.Slot, O.At);
  }
};

struct Function {
  explicit Function(EntityId Id) : Id(Id) {}

  EntityId Id;
  /// With File an index into the files of the link unit.
  std::optional<FunctionDefinition> Definition;
  /// UnsafetyScoreEntitySummary::OpenNonNull, located in the link unit.
  std::vector<ChargeLocation> OpenNonNull;
  /// The exported obligations that depend on each parameter.
  std::map<unsigned, ExportCounts> Own;
  /// Those that depend on several parameters, and Contract exports.
  NoParamExports NoParam;
  /// Where the obligations Own and NoParam count are, sorted.
  std::vector<ExportSite> Exports;
  std::vector<Call> Calls;
  /// As the summary names it, with NameFile an index into the files of the
  /// link unit.
  std::string Name;
  std::optional<unsigned> NameFile;
  bool Internal = false;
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
};

void mergeBody(ChargedObligation &Into, const ChargedObligation &From) {
  Mechanism IntoBy = Into.By;
  bool LifetimeBoundConflict = Into.By == Mechanism::LifetimeBound &&
                               From.By == Mechanism::LifetimeBound &&
                               Into.Trusts != From.Trusts;
  mergeVerdict(Into.By, Into.Conditional, From.By, From.Conditional);
  Into.Trusts = mergeTrusts(Into.By, IntoBy, Into.Trusts, From.By, From.Trusts);
  // Copies proven trusting different callees are proven by neither.
  if (LifetimeBoundConflict) {
    Into.By = Mechanism::None;
    Into.Trusts.reset();
  }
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
/// whose annotation is trusted: the translation units defining it checked
/// it (see Checked annotations in UnsafetyScore.h).
llvm::SmallVector<unsigned, 2>
getTrustedNoEscape(const std::optional<FunctionDefinition> &D) {
  llvm::SmallVector<unsigned, 2> Params;
  if (D)
    for (const CheckedAnnotation &A : D->Annotations)
      if (A.Kind == AnnotationKind::NoEscape &&
          A.Check == AnnotationCheck::Checked)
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

  std::vector<unsigned> FileMap;
  // The declarations translation units see differently: what relies on them
  // being non-null is unsafe.
  std::map<EntityId, llvm::StringRef> Shapes;
  llvm::DenseSet<EntityId> Inconsistent;
  auto NoteShape = [&](const NullabilityView &V) {
    auto [It, Inserted] = Shapes.try_emplace(V.Decl, V.Shape);
    if ((!Inserted && It->second != V.Shape) ||
        llvm::StringRef(V.Shape).contains('|'))
      Inconsistent.insert(V.Decl);
  };
  for (const TranslationUnitFacts *TU : TranslationUnits)
    for (const NullabilityView &V : TU->Views)
      NoteShape(V);
  for (const auto &[Id, S] : Summaries)
    for (const NullabilityView &V : S->Views)
      NoteShape(V);
  // The owner classes defined where a report can locate them: trusting any
  // other class (one no translation unit scores) decides nothing.
  llvm::DenseSet<EntityId> OwnerClasses;
  for (const auto &[Id, S] : Summaries)
    if (S->OwnerInvariant)
      OwnerClasses.insert(Id);
  // The functions the link unit defines, mapped to whether every
  // `lifetimebound` annotation of their definition is trusted (checked): a
  // definition without one, or with one not checked, is not trusted.
  llvm::DenseMap<EntityId, bool> LifetimeBoundChecked;
  for (const auto &[Id, S] : Summaries)
    if (S->Definition) {
      bool Any = false, All = true;
      for (const CheckedAnnotation &A : S->Definition->Annotations)
        if (A.Kind == AnnotationKind::LifetimeBound) {
          Any = true;
          All &= A.Check == AnnotationCheck::Checked;
        }
      LifetimeBoundChecked[Id] = Any && All;
    }
  // The `lifetimebound` annotations of a callee the link unit defines are
  // trusted if checked; those of one it does not define, unchecked, if a
  // summary locates its declaration.
  auto TrustsLifetimeBound = [&](EntityId Callee) {
    if (auto It = LifetimeBoundChecked.find(Callee);
        It != LifetimeBoundChecked.end())
      return It->second;
    return R.Trusted.count(Callee) != 0;
  };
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
    F.Name = S->ReadableName;
    // Where copies in several files are located, the first by path (the
    // files of the result are sorted by path), as the copies were merged
    // before files were entities (see mergeSummaries).
    if (S->NameFile) {
      F.NameFile = FileMap[*S->NameFile];
      for (unsigned File : S->NameFilesElsewhere)
        F.NameFile = std::min(*F.NameFile, FileMap[File]);
    }
    F.Internal = S->Internal;
    if (const std::optional<DeclarationLocation> &D = S->OwnerInvariant)
      F.OwnerInvariant = firstByPath(*D, S->OwnerInvariantElsewhere, FileMap);
    if (S->Definition) {
      F.Definition = *S->Definition;
      F.Definition->setLocation(firstByPath(S->Definition->getLocation(),
                                            S->Definition->Elsewhere, FileMap));
      F.Definition->Elsewhere.clear();
      for (CheckedAnnotation &A : F.Definition->Annotations) {
        A.At = firstByPath(A.At, A.AtElsewhere, FileMap);
        A.AtElsewhere.clear();
      }
    }
    llvm::SmallVector<unsigned, 2> NoEscape = getTrustedNoEscape(F.Definition);
    for (TrustedDeclaration D : S->TrustedDeclarations) {
      D.At.File = FileMap[D.At.File];
      auto [It, Inserted] = R.Trusted.try_emplace(D.Decl, D);
      if (!Inserted && D < It->second)
        It->second = std::move(D);
    }
    // Trusting a class or a declaration no summary locates decides nothing;
    // nor do `lifetimebound` annotations that are not trusted.
    auto Untrusted = [&](const Obligation &O) {
      if (!O.Trusts)
        return false;
      if (O.By == Mechanism::LifetimeBound)
        return !TrustsLifetimeBound(*O.Trusts);
      return O.By == Mechanism::OwnerInvariant
                 ? !OwnerClasses.contains(*O.Trusts)
                 : !R.Trusted.count(*O.Trusts);
    };
    // An Argument export relying on `lifetimebound` annotations that are
    // not trusted is Opaque: what a call knows about its argument does not
    // decide it.
    auto SettleExport = [&](Obligation &O) {
      if (O.By != Mechanism::Exported || !O.Trusts)
        return;
      if (O.Export == ExportKind::Argument && !TrustsLifetimeBound(*O.Trusts))
        O.Export = ExportKind::Opaque;
      O.Trusts.reset();
    };
    for (const DeclarationLocation &D : S->OpenNonNull)
      F.OpenNonNull.push_back(
          Locate(D.File, D.Line, D.Column, D.Expansion, /*Ordinal=*/0));
    for (Obligation O : S->Obligations) {
      SettleExport(O);
      chargeTrustedNoEscape(O, NoEscape);
      std::optional<ExportCounts::Slot> Slot =
          O.By == Mechanism::Exported
              ? ExportCounts::getSlot(O.Category, O.Export)
              : std::nullopt;
      if (Slot) {
        bool ByParam = O.Param && O.Export != ExportKind::Contract;
        ExportCounts &Counts = ByParam ? F.Own[*O.Param] : F.NoParam[O.Params];
        ++Counts[*Slot];
        F.Exports.push_back(
            {ByParam ? O.Param : std::nullopt, ByParam ? ParamSet() : O.Params,
             *Slot, Locate(O.File, O.Line, O.Column, O.Expansion, O.Ordinal)});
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
      if (llvm::any_of(O.Assumes,
                       [&](EntityId D) { return Inconsistent.contains(D); }) ||
          Untrusted(O)) {
        C.By = Mechanism::None;
        C.Conditional.clear();
        C.Trusts.reset();
      }
      C.Owners = Owner;
      R.Body.push_back(std::move(C));
    }
    // An inconsistent declaration is charged where the views trusting what
    // it declares non-null see it.
    for (const NullabilityView &V : S->Views)
      if (V.At && Inconsistent.contains(V.Decl)) {
        ChargedObligation C;
        C.At = Locate(V.At->File, V.At->Line, V.At->Column, V.At->Expansion,
                      /*Ordinal=*/0);
        C.Category = ObligationCategory::Null;
        C.Owners = Owner;
        R.Body.push_back(std::move(C));
      }
    llvm::sort(F.Exports);
    for (const CallSite &C : S->Calls) {
      Call &Made = F.Calls.emplace_back(
          Call{C.Kind, C.Callee,
               Locate(C.File, C.Line, C.Column, C.Expansion, C.Ordinal),
               C.Arguments});
      for (Obligation O : C.IfUnresolved) {
        SettleExport(O);
        chargeTrustedNoEscape(O, NoEscape);
        ChargeLocation At =
            Locate(O.File, O.Line, O.Column, O.Expansion, O.Ordinal);
        if (O.By == Mechanism::Exported) {
          if (std::optional<ExportCounts::Slot> Slot =
                  ExportCounts::getSlot(O.Category, O.Export))
            Made.UnresolvedExports.push_back(
                {O.Param, O.Param ? ParamSet() : O.Params, *Slot, At});
          continue;
        }
        ChargedObligation Charge;
        Charge.At = At;
        Charge.Category = O.Category;
        Charge.By = O.By;
        Charge.Conditional = O.Conditional;
        Charge.Trusts = O.Trusts;
        if (Untrusted(O)) {
          Charge.By = Mechanism::None;
          Charge.Trusts.reset();
        }
        Charge.Owners = Owner;
        Made.UnresolvedBody.push_back(std::move(Charge));
      }
    }
    llvm::append_range(R.AddressTaken, S->AddressTaken);
  }
  EntitySets Unions(&R.Owners);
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

/// What some counts come from: the exports of the parameter \c Param of the
/// function \c Fn (an index into the functions of the graph), or, without
/// one, those of its exports that depend on \c Params.
struct OriginKey {
  unsigned Fn = 0;
  std::optional<unsigned> Param;
  ParamSet Params;

  auto asTuple() const { return std::tie(Fn, Param, Params); }
  bool operator<(const OriginKey &O) const { return asTuple() < O.asTuple(); }
};

/// The function of the origin of counts whose origins are not kept.
constexpr unsigned UnknownOrigin = ~0u;

/// Counts by origin: they sum to the counts they decompose.
using Origins = std::map<OriginKey, ExportCounts>;
/// What depends on no single parameter, by the parameters it depends on, by
/// origin.
using NoParamOrigins = std::map<ParamSet, Origins>;

ExportCounts sumOrigins(const Origins &O) {
  ExportCounts Sum;
  for (const auto &[Key, Row] : O)
    Sum.add(Row);
  return Sum;
}

/// Adds to the origin \p Key of \p Into the slots \p Slots of \p Row, all if
/// none.
void addOrigin(Origins &Into, const OriginKey &Key, const ExportCounts &Row,
               llvm::ArrayRef<ExportCounts::Slot> Slots = {}) {
  ExportCounts Part = Row;
  if (!Slots.empty()) {
    Part = ExportCounts();
    for (ExportCounts::Slot S : Slots)
      Part[S] = Row[S];
  }
  if (!Part.empty())
    Into[Key].add(Part);
}

/// Adds to \p Into the slots \p Slots of \p From, all if none.
void addOrigins(Origins &Into, const Origins &From,
                llvm::ArrayRef<ExportCounts::Slot> Slots = {}) {
  for (const auto &[Key, Row] : From)
    addOrigin(Into, Key, Row, Slots);
}

/// \returns how many obligations \p Row counts, saturating.
uint64_t totalOf(const ExportCounts &Row) {
  uint64_t N = 0;
  for (uint64_t C : Row.Counts)
    N = llvm::SaturatingAdd(N, C);
  return N;
}

/// Keeps the MaxThrough origins with the largest counts (the first by key
/// on a tie), and the unknown one, which takes the counts of the others.
void capOrigins(Origins &O) {
  const OriginKey Unknown{UnknownOrigin, std::nullopt, {}};
  if (O.size() - O.count(Unknown) <= UnsafetyScoreResult::MaxThrough)
    return;
  std::vector<Origins::iterator> Known;
  for (auto It = O.begin(); It != O.end(); ++It)
    if (It->first.Fn != UnknownOrigin)
      Known.push_back(It);
  // Stable: the map is in key order.
  llvm::stable_sort(Known, [&](Origins::iterator L, Origins::iterator R) {
    return totalOf(L->second) > totalOf(R->second);
  });
  ExportCounts Rest;
  for (Origins::iterator It :
       llvm::drop_begin(Known, UnsafetyScoreResult::MaxThrough)) {
    Rest.add(It->second);
    O.erase(It);
  }
  O[Unknown].add(Rest);
}

/// Keeps the MaxSources sources with the largest counts (the first in order
/// on a tie), sorted.
void capSources(std::vector<ChargeSource> &Set) {
  if (Set.size() > UnsafetyScoreResult::MaxSources) {
    llvm::sort(Set, [](const ChargeSource &L, const ChargeSource &R) {
      return L.Count != R.Count ? L.Count > R.Count : L < R;
    });
    Set.erase(Set.begin() + UnsafetyScoreResult::MaxSources, Set.end());
  }
  llvm::sort(Set);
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
    /// The functions with a summary it is charged: those it may call, or,
    /// for a virtual call charged the worst override, that one.
    llvm::SmallVector<unsigned, 1> Functions;
    /// For a virtual call, the override family.
    std::optional<EntityId> Family;
  };

  /// An edge of the parameter graph: the argument of a call forwards the
  /// parameter of the source node to that of \c To, deciding its Lifetime
  /// and Escape Argument and Into exports or not. The edges from the node of
  /// an override family to its methods decide nothing.
  struct Edge {
    unsigned To;
    bool LifetimeDecided = false;
    bool EscapeDecided = false;
    bool IntoDecided = false;
    /// The source node is the implicit object parameter of the caller, which
    /// only takes the exports that ExportCounts::isForObject: the others are
    /// charged at the call.
    bool FromObject = false;
  };

  enum class Fallback { None, Dead, Body, Api };

  void resolveCalls();
  void addUnresolvedCalls();
  void findFallbacks();
  /// Computes what each parameter exports and brings, for the calls as
  /// Targets charges them.
  void computeExports();
  /// Charges each virtual call that may not reach its caller again the
  /// worst method of its family, as computeExports last costed them, if it
  /// stays the worst whatever the callers of the caller decide; every
  /// method otherwise. \returns whether some call is charged other methods
  /// than before.
  bool chooseOverrides();
  /// How many obligations a call would bring if it were charged a method.
  struct OverrideCost {
    /// Charged at the call: whatever the configuration, and, by parameter of
    /// the callee, what a conditional mechanism in force decides.
    uint64_t AtCall = 0;
    std::map<unsigned, uint64_t> AtCallIf;
    /// The caller's, by the parameters of the caller they depend on: what
    /// nothing decides, and, by slot, what the callers of the caller may
    /// decide (the Lifetime and Escape Argument and Into exports).
    std::map<ParamSet, uint64_t> Brought;
    std::map<std::pair<ParamSet, ExportCounts::Slot>, uint64_t> BroughtIf;

    uint64_t total() const;
    /// \returns whether it brings at least as much as \p O whatever is
    /// decided of what it may be decided of, and in every caller of the
    /// caller.
    bool dominates(const OverrideCost &O) const;
    auto asTuple() const {
      return std::tie(AtCall, AtCallIf, Brought, BroughtIf);
    }
  };
  /// \returns what the call \p C of the function \p Fn would bring if it
  /// were charged the method \p Method.
  OverrideCost overrideCost(unsigned Fn, const Call &C, unsigned Method) const;
  void buildParameterGraph();
  void propagate();
  void findThrough();
  void propagateNoParam();
  void chargeCalls();
  void chargeFallbacks();

  /// \returns whether the edge \p E of the parameter graph brings something
  /// its source node does not decide.
  bool carries(const Edge &E) const;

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
                           const NoParamOrigins &Exports, Origins &Charged,
                           NoParamOrigins *Moved);

  /// \returns what the function \p Fn exports itself that depends on no
  /// single parameter.
  NoParamOrigins ownNoParam(unsigned Fn) const;

  unsigned newNode() {
    Own.emplace_back();
    Edges.emplace_back();
    NodeParam.emplace_back();
    return Own.size() - 1;
  }

  unsigned paramNode(unsigned Fn, unsigned Param) {
    auto [It, Inserted] = ParamNodes.try_emplace({Fn, Param}, 0);
    if (Inserted) {
      It->second = newNode();
      NodeParam[It->second] = {Fn, Param};
    }
    return It->second;
  }

  /// \returns the node of the parameter \p Param of the methods of
  /// \p Family, which sums theirs: that of a virtual call charged every
  /// method.
  unsigned familyNode(EntityId Family, unsigned Param);

  /// \returns the node of the parameter \p Param of what \p T calls, if any.
  std::optional<unsigned> calleeNode(const Target &T, unsigned Param);

  /// \returns the parameters with a node of what \p T calls.
  llvm::SmallVector<unsigned, 4> calleeParams(const Target &T) const;

  unsigned addRow(const ExportCounts &Row) {
    Rows.push_back(Row);
    return Rows.size() - 1;
  }

  void mergeCharge(ChargedObligation &Into, const ChargedObligation &From);

  /// Sets the part of \p C that the callee exports itself, \p OwnRow, and
  /// what the rest comes from, the functions \p Through, or more than
  /// MaxThrough if \p Truncated.
  void attribute(ChargedObligation &C, const ExportCounts &OwnRow,
                 llvm::ArrayRef<unsigned> Through, bool Truncated);

  /// \returns the index of the set of the exported obligations that the
  /// counts \p Row, which come from \p From, come from, if any.
  std::optional<unsigned> sourcesOf(const Origins &From,
                                    const ExportCounts &Row);
  /// Likewise for the counts of the node \p Node.
  std::optional<unsigned> nodeSources(unsigned Node);
  unsigned internSources(std::vector<ChargeSource> Set);

  /// The functions a set of the parameter graph lists, sorted, or more
  /// than MaxThrough.
  struct ThroughSet {
    std::vector<unsigned> Functions;
    bool Truncated = false;
  };

  const UnsafetyScoreGraphResult &Graph;
  const VirtualMethodFamilyAnalysisResult &Families;

  llvm::DenseMap<EntityId, unsigned> FunctionIndex;
  /// Indexed like Graph.Functions, then like their calls.
  std::vector<std::vector<Target>> Targets;
  /// What the calls that reach no function the link unit defines charge
  /// (CallSite::IfUnresolved): their body obligations, and the exports of
  /// each function, added to those of its summary.
  std::vector<ChargedObligation> UnresolvedBody;
  std::vector<std::map<unsigned, ExportCounts>> UnresolvedOwn;
  std::vector<NoParamExports> UnresolvedNoParam;
  /// The sorted export sites of the functions that have unresolved calls.
  std::map<unsigned, std::vector<ExportSite>> UnresolvedSites;

  /// \returns where the exports of the function \p Fn are, those of its
  /// unresolved calls among them.
  const std::vector<ExportSite> &exportsOf(unsigned Fn) const {
    auto It = UnresolvedSites.find(Fn);
    return It == UnresolvedSites.end() ? Graph.Functions[Fn].Exports
                                       : It->second;
  }
  std::vector<Fallback> Fallbacks;
  /// The component of each function in the graph of the calls, each
  /// virtual call reaching every method of its family.
  std::vector<unsigned> CallComponent;
  /// The methods of each override family that have a summary.
  std::map<EntityId, llvm::SmallVector<unsigned, 2>> Members;

  std::map<std::pair<unsigned, unsigned>, unsigned> ParamNodes;
  std::map<std::pair<EntityId, unsigned>, unsigned> FamilyNodes;
  /// The functions each node of the parameter graph forwards to,
  /// transitively, as an index into ThroughSets.
  std::vector<unsigned> NodeThrough;
  std::vector<ThroughSet> ThroughSets;
  /// The sets of owners, those of the graph first.
  EntitySets Owners;
  /// What each node of the parameter graph exports itself, and its edges.
  std::vector<ExportCounts> Own;
  std::vector<std::vector<Edge>> Edges;
  /// The function and the parameter of each node, but family nodes.
  std::vector<std::optional<std::pair<unsigned, unsigned>>> NodeParam;
  /// The counts of the charges: first those of the nodes, once propagated.
  std::vector<ExportCounts> Rows;
  /// Where the counts of each node come from, and the index of the set of
  /// sources they make: NoSources if none, NotComputed until computed.
  std::vector<Origins> NodeOrigins;
  std::vector<unsigned> NodeSourceSets;
  static constexpr unsigned NoSources = ~0u;
  static constexpr unsigned NotComputed = ~0u - 1;
  /// The sets of sources of the charges.
  std::vector<std::vector<ChargeSource>> SourceSets;
  std::map<std::vector<ChargeSource>, unsigned> SourceIndex;
  /// Indexed like Graph.Functions: what depends on no single parameter of
  /// the function, its own and what the calls of the functions it forwards
  /// some of those parameters to bring (as if they were inlined, where it
  /// would depend on its parameters), transitively, by the parameters of the
  /// function it depends on, by origin; the functions it comes from, as an
  /// index into ThroughSets; the component of the graph of the calls
  /// forwarding some parameter.
  std::vector<NoParamOrigins> NoParamRows;
  std::vector<unsigned> NoParamThrough;
  std::vector<unsigned> NoParamComponent;
  std::vector<ChargedObligation> Charges;
};

unsigned Charger::familyNode(EntityId Family, unsigned Param) {
  auto [It, Inserted] = FamilyNodes.try_emplace({Family, Param}, 0);
  if (!Inserted)
    return It->second;
  unsigned Node = newNode();
  It->second = Node;
  for (unsigned Method : Members.at(Family)) {
    unsigned To = paramNode(Method, Param);
    Edges[Node].push_back({To});
  }
  return Node;
}

std::optional<unsigned> Charger::calleeNode(const Target &T, unsigned Param) {
  if (T.Functions.size() > 1) {
    if (auto It = FamilyNodes.find({*T.Family, Param}); It != FamilyNodes.end())
      return It->second;
    return std::nullopt;
  }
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
    mergeVerdict(Into.EscapeBy, None, From.EscapeBy, None);
    Pick(ExportCounts::EscapeInto, getMergeRank(Into.IntoBy, None),
         getMergeRank(From.IntoBy, None));
    mergeVerdict(Into.IntoBy, None, From.IntoBy, None);
  }
  // What the callee exports itself is the same in every copy that has the
  // same callee; take the smaller, which an allowlist of the callee covers
  // in either copy.
  const ExportCounts &MyOwn = Into.Own ? Rows[*Into.Own] : Mine;
  const ExportCounts &TheirOwn = From.Own ? Rows[*From.Own] : Theirs;
  ExportCounts OwnRow;
  for (unsigned S = 0; S < ExportCounts::NumSlots; ++S)
    OwnRow.Counts[S] =
        std::min({MyOwn.Counts[S], TheirOwn.Counts[S], Row.Counts[S]});
  Into.Counts = addRow(Row);
  Into.Own = OwnRow == Row ? std::nullopt : std::optional(addRow(OwnRow));
  // The functions the rest comes from in either copy.
  if (From.ThroughTruncated || Into.ThroughTruncated) {
    Into.ThroughTruncated = true;
    Into.Through = std::nullopt;
  } else if (From.Through) {
    llvm::SmallVector<unsigned, 2> Sets = {*From.Through};
    if (Into.Through)
      Sets.push_back(*Into.Through);
    llvm::sort(Sets);
    Sets.erase(llvm::unique(Sets), Sets.end());
    Into.Through = Owners.unite(Sets);
    if (Owners[*Into.Through].size() > UnsafetyScoreResult::MaxThrough) {
      Into.ThroughTruncated = true;
      Into.Through = std::nullopt;
    }
  }
  // The sources of each slot are those of the copy whose count it takes, so
  // that they stand for that count; on a tie, those of the copy that has
  // some, the smaller, whatever the order of the copies.
  if (Into.Sources == From.Sources)
    return;
  auto OfSlot = [&](const ChargedObligation &C, ExportCounts::Slot S) {
    std::vector<ChargeSource> Out;
    if (C.Sources)
      llvm::copy_if(SourceSets[*C.Sources], std::back_inserter(Out),
                    [&](const ChargeSource &Src) { return Src.Slot == S; });
    return Out;
  };
  std::vector<ChargeSource> Merged;
  for (unsigned I = 0; I < ExportCounts::NumSlots; ++I) {
    auto S = static_cast<ExportCounts::Slot>(I);
    if (!Row[S])
      continue;
    std::vector<ChargeSource> MySources = OfSlot(Into, S);
    std::vector<ChargeSource> TheirSources = OfSlot(From, S);
    bool MineOnTie = MySources.empty() != TheirSources.empty()
                         ? !MySources.empty()
                         : MySources <= TheirSources;
    bool TakeMine = Row[S] != Theirs[S] || (Row[S] == Mine[S] && MineOnTie);
    llvm::append_range(Merged, TakeMine ? MySources : TheirSources);
  }
  capSources(Merged);
  Into.Sources = Merged.empty()
                     ? std::nullopt
                     : std::optional(internSources(std::move(Merged)));
}

unsigned Charger::internSources(std::vector<ChargeSource> Set) {
  auto [It, Inserted] =
      SourceIndex.try_emplace(std::move(Set), unsigned(SourceSets.size()));
  if (Inserted)
    SourceSets.push_back(It->first);
  return It->second;
}

std::optional<unsigned> Charger::sourcesOf(const Origins &From,
                                           const ExportCounts &Row) {
  std::vector<ChargeSource> Set;
  for (const auto &[Key, Counts] : From) {
    if (Key.Fn == UnknownOrigin)
      continue;
    const Function &F = Graph.Functions[Key.Fn];
    for (unsigned I = 0; I < ExportCounts::NumSlots; ++I) {
      auto S = static_cast<ExportCounts::Slot>(I);
      uint64_t N = Counts[S];
      if (!N || !Row[S])
        continue;
      // The obligations of the origin, each standing for as many of N as
      // there are chains of calls to it.
      auto Sites =
          std::equal_range(exportsOf(Key.Fn).begin(), exportsOf(Key.Fn).end(),
                           ExportSite{Key.Param, Key.Params, S, {}},
                           [](const ExportSite &L, const ExportSite &R) {
                             return L.key() < R.key();
                           });
      uint64_t Size = std::distance(Sites.first, Sites.second);
      if (!Size)
        continue;
      for (auto [J, Site] : llvm::enumerate(llvm::make_range(Sites))) {
        uint64_t Count = N / Size + (J < N % Size);
        if (Count)
          Set.push_back({Site.At, S, F.Id, Count});
      }
    }
  }
  // Obligations at one location are one source.
  llvm::sort(Set);
  std::vector<ChargeSource> Unique;
  for (const ChargeSource &S : Set) {
    if (!Unique.empty() && Unique.back().At == S.At &&
        Unique.back().Slot == S.Slot && Unique.back().Function == S.Function)
      Unique.back().Count = llvm::SaturatingAdd(Unique.back().Count, S.Count);
    else
      Unique.push_back(S);
  }
  if (Unique.empty())
    return std::nullopt;
  capSources(Unique);
  return internSources(std::move(Unique));
}

std::optional<unsigned> Charger::nodeSources(unsigned Node) {
  unsigned &Set = NodeSourceSets[Node];
  if (Set == NotComputed)
    Set = sourcesOf(NodeOrigins[Node], Rows[Node]).value_or(NoSources);
  return Set == NoSources ? std::nullopt : std::optional(Set);
}

void Charger::attribute(ChargedObligation &C, const ExportCounts &OwnRow,
                        llvm::ArrayRef<unsigned> Through, bool Truncated) {
  const ExportCounts &Row = Rows[C.Counts];
  ExportCounts Clamped;
  for (unsigned S = 0; S < ExportCounts::NumSlots; ++S)
    Clamped.Counts[S] = std::min(OwnRow.Counts[S], Row.Counts[S]);
  if (!(Clamped == Row))
    C.Own = addRow(Clamped);
  if (Truncated || Through.size() > UnsafetyScoreResult::MaxThrough) {
    C.ThroughTruncated = true;
    return;
  }
  if (Through.empty())
    return;
  std::vector<EntityId> Ids;
  for (unsigned Fn : Through)
    Ids.push_back(Graph.Functions[Fn].Id);
  llvm::sort(Ids);
  C.Through = Owners.intern(std::move(Ids));
}

void Charger::run(UnsafetyScoreResult &Out) {
  for (auto [I, F] : llvm::enumerate(Graph.Functions))
    FunctionIndex[F.Id] = I;
  resolveCalls();
  addUnresolvedCalls();
  findFallbacks();
  // A choice only depends on what the callees of its caller bring, so the
  // choices settle from the callees up, one level of the graph of the calls
  // a round; past that bound, which they cannot reach, every method of every
  // family is charged.
  using Clock = std::chrono::steady_clock;
  Clock::time_point Start = Clock::now();
  computeExports();
  [[maybe_unused]] Clock::time_point First = Clock::now();
  unsigned Rounds = 1;
  while (chooseOverrides()) {
    if (++Rounds > Graph.Functions.size() + 1) {
      assert(false && "the choices of overrides do not settle");
      for (std::vector<Target> &Calls : Targets)
        for (Target &T : Calls)
          if (T.Family)
            T.Functions.assign(Members.at(*T.Family).begin(),
                               Members.at(*T.Family).end());
      computeExports();
      break;
    }
    computeExports();
  }
  LLVM_DEBUG({
    auto Seconds = [](Clock::duration D) {
      return std::chrono::duration<double>(D).count();
    };
    llvm::dbgs() << "UnsafetyScore: " << Rounds
                 << " rounds of exports: the first " << Seconds(First - Start)
                 << "s, all " << Seconds(Clock::now() - Start) << "s\n";
  });

  Charges = Graph.Body;
  llvm::append_range(Charges, UnresolvedBody);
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
    if (HasCounts(C)) {
      Table.push_back(Rows[C.Counts]);
      if (C.Own)
        Table.push_back(Rows[*C.Own]);
    }
  llvm::sort(Table);
  Table.erase(llvm::unique(Table), Table.end());
  auto RowIndex = [&](unsigned I) {
    return unsigned(llvm::lower_bound(Table, Rows[I]) - Table.begin());
  };
  for (ChargedObligation &C : Charges)
    if (HasCounts(C)) {
      C.Counts = RowIndex(C.Counts);
      if (C.Own)
        C.Own = RowIndex(*C.Own);
    }

  // Likewise, the sets of owners (and of functions passed through), each
  // copied once.
  std::vector<unsigned> Used;
  for (const ChargedObligation &C : Charges)
    for (std::optional<unsigned> Set : {C.Owners, C.Through})
      if (Set)
        Used.push_back(*Set);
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
    for (std::optional<unsigned> *Set : {&C.Owners, &C.Through})
      if (*Set)
        **Set = NewIndex.lookup(**Set);

  // Likewise, the sets of sources, of only the slots the charges pay for.
  std::vector<unsigned> UsedSources;
  for (ChargedObligation &C : Charges) {
    if (!C.Sources)
      continue;
    std::vector<ChargeSource> Paid;
    llvm::copy_if(SourceSets[*C.Sources], std::back_inserter(Paid),
                  [&](const ChargeSource &S) { return paysSlot(C, S.Slot); });
    if (Paid.size() != SourceSets[*C.Sources].size())
      C.Sources = Paid.empty() ? std::nullopt
                               : std::optional(internSources(std::move(Paid)));
    if (C.Sources)
      UsedSources.push_back(*C.Sources);
  }
  llvm::sort(UsedSources, [&](unsigned L, unsigned R) {
    return SourceSets[L] < SourceSets[R];
  });
  UsedSources.erase(llvm::unique(UsedSources), UsedSources.end());
  llvm::DenseMap<unsigned, unsigned> NewSourceIndex;
  for (auto [I, Set] : llvm::enumerate(UsedSources)) {
    NewSourceIndex[Set] = I;
    Out.Sources.push_back(std::move(SourceSets[Set]));
  }
  for (ChargedObligation &C : Charges)
    if (C.Sources)
      C.Sources = NewSourceIndex.lookup(*C.Sources);

  // The names of the entities the charges refer to.
  llvm::DenseSet<EntityId> Referred;
  for (const std::vector<EntityId> &Set : OwnerTable)
    Referred.insert(Set.begin(), Set.end());
  for (const std::vector<ChargeSource> &Set : Out.Sources)
    for (const ChargeSource &S : Set)
      Referred.insert(S.Function);
  for (const ChargedObligation &C : Charges)
    for (std::optional<EntityId> Id : {C.Callee, C.Override, C.Trusts})
      if (Id)
        Referred.insert(*Id);
  // The annotations whose credit depends on a warning, trusted or not, and
  // the functions they annotate.
  for (const Function &F : Graph.Functions) {
    if (!F.Definition || F.Definition->Annotations.empty())
      continue;
    Referred.insert(F.Id);
    for (const CheckedAnnotation &A : F.Definition->Annotations)
      Out.Annotations.push_back({F.Id, A});
  }
  // The declarations trusted unchecked have no summary of their own, unless
  // they are contributors too (a global variable holding a pointer to a
  // function); those trusting them name and locate them.
  // So do the callees outside the link unit whose `lifetimebound` charges
  // trust.
  llvm::DenseSet<EntityId> TrustedUnchecked;
  for (const ChargedObligation &C : Charges) {
    if (!C.Trusts)
      continue;
    if (C.By == Mechanism::UncheckedAnnotation)
      TrustedUnchecked.insert(*C.Trusts);
    if (C.By == Mechanism::LifetimeBound) {
      auto It = FunctionIndex.find(*C.Trusts);
      if (It == FunctionIndex.end() || !Graph.Functions[It->second].Definition)
        TrustedUnchecked.insert(*C.Trusts);
    }
  }
  for (EntityId Id : Referred) {
    std::optional<ChargedEntity> E;
    if (auto It = FunctionIndex.find(Id); It != FunctionIndex.end()) {
      const Function &F = Graph.Functions[It->second];
      E = ChargedEntity{Id, F.Name, F.NameFile, F.Internal, F.OwnerInvariant};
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
  Out.Counts = std::move(Table);
  Out.Owners = std::move(OwnerTable);
  Out.Charges = std::move(Charges);
}

bool Charger::carries(const Edge &E) const {
  const ExportCounts &Row = Rows[E.To];
  for (unsigned I = 0; I < ExportCounts::NumSlots; ++I) {
    auto S = static_cast<ExportCounts::Slot>(I);
    if (!Row[S] || (S == ExportCounts::LifetimeArgument && E.LifetimeDecided) ||
        (S == ExportCounts::EscapeArgument && E.EscapeDecided) ||
        (S == ExportCounts::EscapeInto && E.IntoDecided) ||
        (E.FromObject && !ExportCounts::isForObject(S)))
      continue;
    return true;
  }
  return false;
}

void Charger::findThrough() {
  std::vector<std::optional<unsigned>> NodeFunction(Own.size());
  for (size_t N = 0; N < Own.size(); ++N)
    if (NodeParam[N])
      NodeFunction[N] = NodeParam[N]->first;
  // Only what brings something: a callee that exports nothing for the
  // parameter, or only what the argument decides, is not where the charge
  // comes from.
  std::vector<std::vector<unsigned>> Successors(Own.size());
  for (size_t N = 0; N < Own.size(); ++N)
    for (const Edge &E : Edges[N])
      if (carries(E))
        Successors[N].push_back(E.To);

  std::map<std::pair<std::vector<unsigned>, bool>, unsigned> Index;
  auto Intern = [&](ThroughSet Set) {
    auto [It, Inserted] = Index.try_emplace({Set.Functions, Set.Truncated},
                                            unsigned(ThroughSets.size()));
    if (Inserted)
      ThroughSets.push_back(std::move(Set));
    return It->second;
  };
  // Callees first: each component gets the functions of the components it
  // has edges to and theirs, and its own if it is a cycle.
  std::vector<unsigned> Of;
  std::vector<std::vector<unsigned>> Components = findSCCs(Successors, Of);
  std::vector<unsigned> ComponentSet(Components.size());
  for (auto [C, Component] : llvm::enumerate(Components)) {
    ThroughSet Set;
    bool Cycle =
        Component.size() > 1 ||
        llvm::is_contained(Successors[Component.front()], Component.front());
    for (unsigned N : Component) {
      if (Cycle && NodeFunction[N])
        Set.Functions.push_back(*NodeFunction[N]);
      for (unsigned To : Successors[N]) {
        if (Of[To] == C)
          continue;
        const ThroughSet &Theirs = ThroughSets[ComponentSet[Of[To]]];
        Set.Truncated |= Theirs.Truncated;
        llvm::append_range(Set.Functions, Theirs.Functions);
        if (NodeFunction[To])
          Set.Functions.push_back(*NodeFunction[To]);
      }
      if (Set.Truncated)
        break;
    }
    llvm::sort(Set.Functions);
    Set.Functions.erase(llvm::unique(Set.Functions), Set.Functions.end());
    if (Set.Truncated || Set.Functions.size() > UnsafetyScoreResult::MaxThrough)
      Set = {{}, true};
    ComponentSet[C] = Intern(std::move(Set));
  }
  NodeThrough.resize(Own.size());
  for (size_t N = 0; N < Own.size(); ++N)
    NodeThrough[N] = ComponentSet[Of[N]];
}

void Charger::splitNoParam(llvm::ArrayRef<CallArgument> Args,
                           const NoParamOrigins &Exports, Origins &Charged,
                           NoParamOrigins *Moved) {
  for (const auto &[Params, From] : Exports) {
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
    for (const auto &[Key, Row] : From) {
      for (unsigned I = 0; I < ExportCounts::NumSlots; ++I) {
        auto S = static_cast<ExportCounts::Slot>(I);
        if (!Row[S])
          continue;
        const ParamSet &To = ExportCounts::isForObject(S) ? All : NotObject;
        uint64_t *Into = nullptr;
        if (To.empty())
          Into = &Charged[Key][S];
        else if (Moved)
          Into = &(*Moved)[To][Key][S];
        if (Into)
          *Into = llvm::SaturatingAdd(*Into, Row[S]);
      }
    }
  }
}

NoParamOrigins Charger::ownNoParam(unsigned Fn) const {
  NoParamOrigins Out;
  for (const auto &[Params, Row] : Graph.Functions[Fn].NoParam)
    Out[Params][OriginKey{Fn, std::nullopt, Params}] = Row;
  for (const auto &[Params, Row] : UnresolvedNoParam[Fn])
    Out[Params][OriginKey{Fn, std::nullopt, Params}].add(Row);
  return Out;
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
  NoParamRows.assign(N, NoParamOrigins());
  NoParamThrough.assign(N, 0);
  // Callees first. The calls within a component move nothing: what they
  // would move would come back to them, and, but for a recursive call, they
  // are charged everything instead (see chargeCalls).
  for (const std::vector<unsigned> &Component :
       findSCCs(Successors, NoParamComponent)) {
    for (unsigned Fn : Component) {
      NoParamOrigins &Row = NoParamRows[Fn];
      Row = ownNoParam(Fn);
      ThroughSet Set;
      for (auto [C, T] :
           llvm::zip_equal(Graph.Functions[Fn].Calls, Targets[Fn])) {
        if (T.Indirect)
          continue;
        for (unsigned To : T.Functions) {
          if (NoParamComponent[To] == NoParamComponent[Fn])
            continue;
          Origins Charged;
          NoParamOrigins Moved;
          splitNoParam(C.Arguments, NoParamRows[To], Charged, &Moved);
          if (Moved.empty())
            continue;
          for (const auto &[Params, From] : Moved)
            addOrigins(Row[Params], From);
          const ThroughSet &Theirs = ThroughSets[NoParamThrough[To]];
          Set.Truncated |= Theirs.Truncated;
          llvm::append_range(Set.Functions, Theirs.Functions);
          auto HasParams = [](const auto &E) { return !E.first.empty(); };
          if (llvm::any_of(Graph.Functions[To].NoParam, HasParams) ||
              llvm::any_of(UnresolvedNoParam[To], HasParams))
            Set.Functions.push_back(To);
        }
      }
      llvm::sort(Set.Functions);
      Set.Functions.erase(llvm::unique(Set.Functions), Set.Functions.end());
      if (Set.Truncated ||
          Set.Functions.size() > UnsafetyScoreResult::MaxThrough)
        Set = {{}, true};
      ThroughSets.push_back(std::move(Set));
      NoParamThrough[Fn] = ThroughSets.size() - 1;
      for (auto &[Params, From] : Row)
        capOrigins(From);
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
        T.Indirect = true;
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
          T.Indirect = true;
          continue;
        }
        T.Family = Family->second;
        T.Functions.append(It->second);
        continue;
      }
      if (auto It = FunctionIndex.find(*C.Callee); It != FunctionIndex.end())
        T.Functions.push_back(It->second);
    }
  }
}

void Charger::addUnresolvedCalls() {
  size_t N = Graph.Functions.size();
  UnresolvedOwn.assign(N, {});
  UnresolvedNoParam.assign(N, {});
  for (auto [Fn, F] : llvm::enumerate(Graph.Functions)) {
    for (auto [C, T] : llvm::zip_equal(F.Calls, Targets[Fn])) {
      if (C.UnresolvedBody.empty() && C.UnresolvedExports.empty())
        continue;
      // A function of the link unit it may reach exports what it does with
      // its arguments itself.
      if (!T.Indirect && llvm::any_of(T.Functions, [&](unsigned Callee) {
            return Graph.Functions[Callee].Definition.has_value();
          }))
        continue;
      llvm::append_range(UnresolvedBody, C.UnresolvedBody);
      if (C.UnresolvedExports.empty())
        continue;
      auto [It, Inserted] = UnresolvedSites.try_emplace(Fn);
      if (Inserted)
        It->second = F.Exports;
      for (const ExportSite &Site : C.UnresolvedExports) {
        ExportCounts &Row = Site.Param ? UnresolvedOwn[Fn][*Site.Param]
                                       : UnresolvedNoParam[Fn][Site.Params];
        ++Row[Site.Slot];
        It->second.push_back(Site);
      }
    }
  }
  for (auto &[Fn, Sites] : UnresolvedSites)
    llvm::sort(Sites);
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
  CallComponent = std::move(Of);
}

void Charger::computeExports() {
  Own.clear();
  Edges.clear();
  NodeParam.clear();
  ParamNodes.clear();
  FamilyNodes.clear();
  ThroughSets.clear();
  buildParameterGraph();
  propagate();
  findThrough();
  propagateNoParam();
}

Charger::OverrideCost Charger::overrideCost(unsigned Fn, const Call &C,
                                            unsigned Method) const {
  auto Decides = [](Mechanism M) {
    Verdict V = getVerdict(M);
    return V == Verdict::Discharged || V == Verdict::Trapped;
  };
  auto Add = [](uint64_t &Into, uint64_t N) {
    Into = llvm::SaturatingAdd(Into, N);
  };
  OverrideCost Cost;
  for (auto It = ParamNodes.lower_bound({Method, 0});
       It != ParamNodes.end() && It->first.first == Method; ++It) {
    unsigned Param = It->first.second;
    const ExportCounts &Row = Rows[It->second];
    auto Arg = llvm::find_if(
        C.Arguments, [&](const CallArgument &A) { return A.Param == Param; });
    const CallArgument *A = Arg == C.Arguments.end() ? nullptr : &*Arg;
    for (unsigned I = 0; I < ExportCounts::NumSlots; ++I) {
      auto S = static_cast<ExportCounts::Slot>(I);
      uint64_t N = Row[S];
      if (!N || S == ExportCounts::BoundsContract)
        continue;
      Mechanism By = Mechanism::None;
      bool Decidable = true;
      if (S == ExportCounts::LifetimeArgument)
        By = A ? A->Lifetime : Mechanism::None;
      else if (S == ExportCounts::EscapeArgument)
        By = A ? A->Escape : Mechanism::None;
      else if (S == ExportCounts::EscapeInto)
        By = A ? A->Into : Mechanism::None;
      else
        Decidable = false;
      // What the argument decides is charged at the call (see paysSlot).
      if (By != Mechanism::None) {
        if (!Decides(By))
          Add(Cost.AtCall, N);
        continue;
      }
      // The rest of what a forwarding argument passes is the caller's (see
      // chargeCalls), but what the caller's `this` does not take, and the
      // escapes its trusted `noescape` parameter keeps.
      if (A && A->Forwards &&
          !(*A->Forwards == ImplicitObjectParam &&
            !ExportCounts::isForObject(S)) &&
          !(S == ExportCounts::EscapeArgument &&
            keepsEscapes(Fn, *A->Forwards))) {
        ParamSet Group = {*A->Forwards};
        if (Decidable)
          Add(Cost.BroughtIf[{Group, S}], N);
        else
          Add(Cost.Brought[Group], N);
        continue;
      }
      // A conditional mechanism in force may decide the Lifetime exports.
      if (S == ExportCounts::LifetimeArgument && A && !A->Conditional.empty())
        Add(Cost.AtCallIf[Param], N);
      else
        Add(Cost.AtCall, N);
    }
  }
  // What depends on no single parameter: charged at the call but Contract
  // exports, or the caller's (see chargeCalls and propagateNoParam).
  Origins Charged;
  NoParamOrigins Moved;
  splitNoParam(C.Arguments, NoParamRows[Method], Charged, &Moved);
  ExportCounts AtCall = sumOrigins(Charged);
  AtCall[ExportCounts::BoundsContract] = 0;
  Add(Cost.AtCall, totalOf(AtCall));
  for (const auto &[Params, From] : Moved)
    Add(Cost.Brought[Params], totalOf(sumOrigins(From)));
  return Cost;
}

uint64_t Charger::OverrideCost::total() const {
  uint64_t N = AtCall;
  for (const auto &[K, V] : AtCallIf)
    N = llvm::SaturatingAdd(N, V);
  for (const auto &[K, V] : Brought)
    N = llvm::SaturatingAdd(N, V);
  for (const auto &[K, V] : BroughtIf)
    N = llvm::SaturatingAdd(N, V);
  return N;
}

bool Charger::OverrideCost::dominates(const OverrideCost &O) const {
  // With the parts in Ifs decided or not, independently: Base + the
  // undecided parts of Ifs >= O's, in every case, iff Base + the smaller of
  // each part >= O.Base + all of O's parts.
  auto Holds = [](uint64_t Base, uint64_t OBase, auto MineIfs, auto TheirIfs) {
    uint64_t Mine = Base, Theirs = OBase;
    for (const auto &[K, V] : TheirIfs) {
      auto It = MineIfs.find(K);
      uint64_t M = It == MineIfs.end() ? 0 : It->second;
      Mine = llvm::SaturatingAdd(Mine, std::min(M, V));
      Theirs = llvm::SaturatingAdd(Theirs, V);
    }
    return Mine >= Theirs;
  };
  if (!Holds(AtCall, O.AtCall, AtCallIf, O.AtCallIf))
    return false;
  // Each group of parameters of the caller reaches its own callers, as many
  // times as there are chains of calls to them, maybe none.
  std::set<ParamSet> Groups;
  for (const auto &[G, V] : Brought)
    Groups.insert(G);
  for (const auto &[G, V] : O.Brought)
    Groups.insert(G);
  for (const auto &[K, V] : O.BroughtIf)
    Groups.insert(K.first);
  for (const ParamSet &G : Groups) {
    auto Of = [&](const std::map<ParamSet, uint64_t> &M) {
      auto It = M.find(G);
      return It == M.end() ? 0 : It->second;
    };
    auto IfsOf = [&](const auto &M) {
      std::map<ExportCounts::Slot, uint64_t> Out;
      for (const auto &[K, V] : M)
        if (K.first == G)
          Out[K.second] = V;
      return Out;
    };
    if (!Holds(Of(Brought), Of(O.Brought), IfsOf(BroughtIf),
               IfsOf(O.BroughtIf)))
      return false;
  }
  return true;
}

bool Charger::chooseOverrides() {
  // Whatever the link order: by what the method brings, then where it is
  // defined (the files are sorted by path), then its name, then the counts.
  using Candidate = std::pair<unsigned, OverrideCost>;
  auto Worse = [&](const Candidate &L, const Candidate &R) {
    if (L.second.total() != R.second.total())
      return L.second.total() > R.second.total();
    const Function &LF = Graph.Functions[L.first],
                   &RF = Graph.Functions[R.first];
    auto At = [](const FunctionDefinition &D) {
      return std::tie(D.File, D.Line, D.Column, D.Expansion);
    };
    if (At(*LF.Definition) != At(*RF.Definition))
      return At(*LF.Definition) < At(*RF.Definition);
    if (LF.Name != RF.Name)
      return LF.Name < RF.Name;
    return R.second.asTuple() < L.second.asTuple();
  };
  bool Changed = false;
  for (auto [Fn, F] : llvm::enumerate(Graph.Functions)) {
    for (auto [C, T] : llvm::zip_equal(F.Calls, Targets[Fn])) {
      if (!T.Family)
        continue;
      const llvm::SmallVector<unsigned, 2> &Methods = Members.at(*T.Family);
      llvm::SmallVector<unsigned, 2> Charged(Methods);
      // A call that may reach its caller again may dispatch to another
      // method each time: the component is one inlined body, as with every
      // method inlined.
      if (llvm::none_of(Methods, [&, Fn = Fn](unsigned Method) {
            return CallComponent[Method] == CallComponent[Fn];
          })) {
        std::vector<Candidate> Candidates;
        for (unsigned Method : Methods)
          if (Graph.Functions[Method].Definition)
            Candidates.emplace_back(Method, overrideCost(Fn, C, Method));
        llvm::sort(Candidates, Worse);
        // The worst here must stay the worst whatever the callers of the
        // caller decide of what it brings them; if none does, every method
        // is charged.
        for (const Candidate &Best : Candidates)
          if (llvm::all_of(Candidates, [&](const Candidate &Other) {
                return Best.second.dominates(Other.second);
              })) {
            Charged.assign({Best.first});
            break;
          }
      }
      if (!llvm::equal(T.Functions, Charged)) {
        T.Functions.assign(Charged.begin(), Charged.end());
        Changed = true;
      }
    }
  }
  return Changed;
}

void Charger::buildParameterGraph() {
  for (auto [Fn, F] : llvm::enumerate(Graph.Functions))
    for (const auto &[Param, Counts] : F.Own) {
      unsigned Node = paramNode(Fn, Param);
      Own[Node] = Counts;
    }
  for (auto [Fn, Params] : llvm::enumerate(UnresolvedOwn))
    for (const auto &[Param, Counts] : Params)
      Own[paramNode(Fn, Param)].add(Counts);
  // A parameter may export nothing itself yet forward to another call.
  for (auto [Fn, F] : llvm::enumerate(Graph.Functions))
    for (auto [C, T] : llvm::zip_equal(F.Calls, Targets[Fn]))
      for (const CallArgument &A : C.Arguments)
        if (A.Forwards && !T.Indirect && !T.Functions.empty()) {
          paramNode(Fn, *A.Forwards);
          for (unsigned Callee : T.Functions)
            paramNode(Callee, A.Param);
        }
  // Every parameter node exists, so the family nodes of the virtual calls
  // charged every method sum all of them.
  for (auto [Fn, F] : llvm::enumerate(Graph.Functions))
    for (const Target &T : Targets[Fn])
      if (T.Functions.size() > 1)
        for (unsigned Param : calleeParams(T))
          familyNode(*T.Family, Param);
  for (auto [Fn, F] : llvm::enumerate(Graph.Functions)) {
    for (auto [C, T] : llvm::zip_equal(F.Calls, Targets[Fn])) {
      if (T.Indirect || T.Functions.empty())
        continue;
      for (const CallArgument &A : C.Arguments) {
        if (!A.Forwards)
          continue;
        unsigned To = *calleeNode(T, A.Param);
        unsigned From = paramNode(Fn, *A.Forwards);
        // A trusted `noescape` parameter keeps what escapes through the
        // callee: it is charged at the call (chargeCalls).
        Edges[From].push_back(
            {To, A.Lifetime != Mechanism::None,
             A.Escape != Mechanism::None || keepsEscapes(Fn, *A.Forwards),
             A.Into != Mechanism::None, *A.Forwards == ImplicitObjectParam});
      }
    }
  }
}

void Charger::propagate() {
  // The obligations of a class are decided by the same forwarding
  // arguments, and taken by the same parameters, so they propagate over the
  // same edges.
  struct Class {
    llvm::SmallVector<ExportCounts::Slot, 4> Slots;
    bool Edge::*DecidedBy;
    bool ForObject;
  };
  const Class Classes[] = {
      {{ExportCounts::LifetimeArgument}, &Edge::LifetimeDecided, false},
      {{ExportCounts::EscapeArgument}, &Edge::EscapeDecided, false},
      {{ExportCounts::EscapeInto}, &Edge::IntoDecided, true},
      {{ExportCounts::LifetimeOpaque, ExportCounts::BoundsArgument,
        ExportCounts::BoundsOpaque, ExportCounts::EscapeOpaque},
       nullptr,
       false},
      {{ExportCounts::CastArgument, ExportCounts::CastOpaque,
        ExportCounts::UnionArgument, ExportCounts::UnionOpaque},
       nullptr,
       true},
  };
  Rows.assign(Own.size(), ExportCounts());
  NodeOrigins.assign(Own.size(), Origins());
  NodeSourceSets.assign(Own.size(), NotComputed);
  std::vector<std::vector<unsigned>> Successors(Own.size());
  std::vector<unsigned> Of;
  for (const Class &K : Classes) {
    for (size_t N = 0; N < Own.size(); ++N) {
      Successors[N].clear();
      for (const Edge &E : Edges[N])
        if ((!K.DecidedBy || !(E.*K.DecidedBy)) &&
            (K.ForObject || !E.FromObject))
          Successors[N].push_back(E.To);
    }
    // Callees first, so every edge leaving a component reaches a component
    // that is done. A component is one inlined body: each of its nodes gets
    // what all of them export and what all the edges leaving it bring, from
    // the same origins.
    for (const std::vector<unsigned> &Component : findSCCs(Successors, Of)) {
      ExportCounts Total;
      Origins From;
      for (unsigned N : Component) {
        for (ExportCounts::Slot S : K.Slots)
          Total[S] = llvm::SaturatingAdd(Total[S], Own[N][S]);
        if (NodeParam[N])
          addOrigin(From,
                    OriginKey{NodeParam[N]->first, NodeParam[N]->second, {}},
                    Own[N], K.Slots);
        for (unsigned To : Successors[N])
          if (Of[To] != Of[N]) {
            for (ExportCounts::Slot S : K.Slots)
              Total[S] = llvm::SaturatingAdd(Total[S], Rows[To][S]);
            addOrigins(From, NodeOrigins[To], K.Slots);
          }
      }
      capOrigins(From);
      for (unsigned N : Component) {
        for (ExportCounts::Slot S : K.Slots)
          Rows[N][S] = Total[S];
        addOrigins(NodeOrigins[N], From);
      }
    }
  }
}

void Charger::chargeCalls() {
  for (auto [Fn, F] : llvm::enumerate(Graph.Functions)) {
    for (auto [C, T] : llvm::zip_equal(F.Calls, Targets[Fn])) {
      if (T.Indirect) {
        ChargedObligation Charge;
        Charge.Origin = ChargeOrigin::IndirectCall;
        Charge.At = C.At;
        Charge.Callee = C.Callee;
        Charge.Owners = Fn;
        Charges.push_back(std::move(Charge));
        continue;
      }
      if (T.Functions.empty())
        continue;

      // A virtual call charged one method records it.
      std::optional<EntityId> Override;
      if (T.Family && T.Functions.size() == 1)
        Override = Graph.Functions[T.Functions.front()].Id;

      // What depends on no single parameter of the callee is the caller's
      // when the call forwards some parameter it depends on (see
      // propagateNoParam). Within a component of that graph, nothing is,
      // but what a recursive call forwards, which its caller has already.
      Origins NoParamFrom, OwnFrom;
      std::vector<unsigned> Through;
      bool Truncated = false;
      for (unsigned Callee : T.Functions) {
        llvm::ArrayRef<CallArgument> Args = C.Arguments;
        if (Callee != Fn && NoParamComponent[Callee] == NoParamComponent[Fn])
          Args = {};
        Origins Charged;
        splitNoParam(Args, NoParamRows[Callee], Charged, nullptr);
        for (auto &[Key, Row] : Charged)
          Row[ExportCounts::BoundsContract] = 0;
        if (sumOrigins(Charged).empty())
          continue;
        addOrigins(NoParamFrom, Charged);
        splitNoParam(Args, ownNoParam(Callee), OwnFrom, nullptr);
        const ThroughSet &Theirs = ThroughSets[NoParamThrough[Callee]];
        Truncated |= Theirs.Truncated;
        llvm::append_range(Through, Theirs.Functions);
      }
      ExportCounts NoParam = sumOrigins(NoParamFrom);
      if (!NoParam.empty()) {
        ChargedObligation Charge;
        Charge.Origin = ChargeOrigin::Call;
        Charge.At = C.At;
        Charge.Callee = C.Callee;
        Charge.Override = Override;
        Charge.Owners = Fn;
        Charge.Counts = addRow(NoParam);
        // The methods of a family are not the callee the call names; an
        // allowlist covers the call only if it covers every one of them.
        ExportCounts OwnNoParam = sumOrigins(OwnFrom);
        if (T.Family) {
          OwnNoParam = ExportCounts();
          llvm::append_range(Through, Members.at(*T.Family));
        }
        llvm::sort(Through);
        Through.erase(llvm::unique(Through), Through.end());
        attribute(Charge, OwnNoParam, Through, Truncated);
        Charge.Sources = sourcesOf(NoParamFrom, NoParam);
        Charges.push_back(std::move(Charge));
      }

      for (unsigned Param : calleeParams(T)) {
        std::optional<unsigned> Node = calleeNode(T, Param);
        if (!Node || Rows[*Node].empty())
          continue;
        ChargedObligation Charge;
        Charge.Origin = ChargeOrigin::Call;
        Charge.At = C.At;
        Charge.Callee = C.Callee;
        Charge.Override = Override;
        Charge.Owners = Fn;
        Charge.Param = Param;
        Charge.Counts = *Node;
        if (auto A = llvm::find_if(C.Arguments,
                                   [Param = Param](const CallArgument &A) {
                                     return A.Param == Param;
                                   });
            A != C.Arguments.end()) {
          Charge.LifetimeBy = A->Lifetime;
          Charge.Conditional = A->Conditional;
          Charge.EscapeBy = A->Escape;
          Charge.IntoBy = A->Into;
          Charge.Forwards = A->Forwards;
        }
        ExportCounts OwnRow = Own[*Node];
        if (Charge.Forwards == ImplicitObjectParam) {
          // The caller's `this` only takes the exports that
          // ExportCounts::isForObject (see propagate): the others are
          // charged here.
          ExportCounts Row = Rows[*Node];
          for (unsigned I = 0; I < ExportCounts::NumSlots; ++I)
            if (ExportCounts::isForObject(ExportCounts::Slot(I)))
              Row.Counts[I] = OwnRow.Counts[I] = 0;
          if (Row.empty())
            continue;
          Charge.Counts = addRow(Row);
          Charge.Forwards = std::nullopt;
        } else if (Charge.Forwards && keepsEscapes(Fn, *Charge.Forwards)) {
          // The caller's trusted `noescape` parameter does not take what
          // escapes through the callee (see buildParameterGraph): it is
          // charged here, as in the caller's body, with what the argument
          // decides. The rest is the caller's.
          ExportCounts Row;
          for (ExportCounts::Slot S :
               {ExportCounts::EscapeArgument, ExportCounts::LifetimeArgument,
                ExportCounts::EscapeInto})
            if (S == ExportCounts::EscapeArgument || paysSlot(Charge, S))
              Row[S] = Rows[*Node][S];
          ExportCounts OwnPart;
          for (unsigned I = 0; I < ExportCounts::NumSlots; ++I)
            if (Row.Counts[I])
              OwnPart.Counts[I] = OwnRow.Counts[I];
          if (Row.empty())
            continue;
          Charge.Counts = addRow(Row);
          OwnRow = OwnPart;
          Charge.Forwards = std::nullopt;
        } else if (Charge.Forwards && Charge.LifetimeBy == Mechanism::None &&
                   Charge.EscapeBy == Mechanism::None &&
                   Charge.IntoBy == Mechanism::None) {
          // What a forwarding argument does not decide is its caller's.
          continue;
        }
        const ThroughSet &Through = ThroughSets[NodeThrough[*Node]];
        if (Override) {
          // The override is not the callee the call names, and an allowlist
          // covers the call only if it covers every method of the family,
          // as with the family node of the other virtual calls.
          std::vector<unsigned> Functions = Through.Functions;
          llvm::append_range(Functions, Members.at(*T.Family));
          llvm::sort(Functions);
          Functions.erase(llvm::unique(Functions), Functions.end());
          attribute(Charge, ExportCounts(), Functions, Through.Truncated);
        } else {
          attribute(Charge, OwnRow, Through.Functions, Through.Truncated);
        }
        Charge.Sources =
            Charge.Counts == *Node
                ? nodeSources(*Node)
                : sourcesOf(NodeOrigins[*Node], Rows[Charge.Counts]);
        Charges.push_back(std::move(Charge));
      }
    }
  }
}

void Charger::chargeFallbacks() {
  ExportCounts TrustedRow;
  TrustedRow[ExportCounts::NullTrusted] = 1;
  // For code outside the link unit, the stores to the declarations declared
  // non-null that it may write unchecked.
  for (const Function &F : Graph.Functions)
    for (const ChargeLocation &At : F.OpenNonNull) {
      ChargedObligation Charge;
      Charge.Origin = ChargeOrigin::ApiFallback;
      Charge.Callee = F.Id;
      Charge.At = At;
      Charge.Counts = addRow(TrustedRow);
      Charges.push_back(std::move(Charge));
    }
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
    // A function without a definition (that has no location) is charged
    // in the file naming it.
    if (F.Definition)
      Charge.At = {F.Definition->File, F.Definition->Line, F.Definition->Column,
                   F.Definition->Expansion, 0};
    else if (F.NameFile)
      Charge.At = {*F.NameFile, 0, 0, 0, 0};
    else
      continue;
    Origins NoParamFrom, OwnFrom;
    splitNoParam({}, NoParamRows[Fn], NoParamFrom, nullptr);
    splitNoParam({}, ownNoParam(Fn), OwnFrom, nullptr);
    ExportCounts NoParamRow = sumOrigins(NoParamFrom);
    if (!NoParamRow.empty()) {
      ChargedObligation NoParamCharge = Charge;
      NoParamCharge.Counts = addRow(NoParamRow);
      const ThroughSet &Through = ThroughSets[NoParamThrough[Fn]];
      attribute(NoParamCharge, sumOrigins(OwnFrom), Through.Functions,
                Through.Truncated);
      NoParamCharge.Sources = sourcesOf(NoParamFrom, NoParamRow);
      Charges.push_back(std::move(NoParamCharge));
    }
    // For unknown callers outside the link unit, the conversions to the
    // parameters declared non-null that the body relies on. The callers
    // that take its address are charged where they do, those outside the
    // link unit not: a function both address-taken and external has them in
    // API fallbacks of their own.
    llvm::ArrayRef<unsigned> Trusted;
    if (F.Definition && F.Definition->Vis == FunctionVisibility::External)
      Trusted = F.Definition->TrustedParams;
    llvm::SmallVector<unsigned, 4> Charged;
    for (auto It = ParamNodes.lower_bound({Fn, 0});
         It != ParamNodes.end() && It->first.first == Fn; ++It) {
      unsigned Param = It->first.second;
      bool IsTrusted = Origin == ChargeOrigin::ApiFallback &&
                       llvm::is_contained(Trusted, Param);
      if (Rows[It->second].empty() && !IsTrusted)
        continue;
      ChargedObligation ParamCharge = Charge;
      ParamCharge.Param = Param;
      ParamCharge.Counts = It->second;
      ExportCounts OwnRow = Own[It->second];
      if (IsTrusted) {
        ExportCounts Row = Rows[It->second];
        Row.add(TrustedRow);
        OwnRow.add(TrustedRow);
        ParamCharge.Counts = addRow(Row);
        Charged.push_back(Param);
      }
      const ThroughSet &Through = ThroughSets[NodeThrough[It->second]];
      attribute(ParamCharge, OwnRow, Through.Functions, Through.Truncated);
      ParamCharge.Sources =
          ParamCharge.Counts == It->second
              ? nodeSources(It->second)
              : sourcesOf(NodeOrigins[It->second], Rows[ParamCharge.Counts]);
      Charges.push_back(std::move(ParamCharge));
    }
    for (unsigned Param : Trusted) {
      if (llvm::is_contained(Charged, Param))
        continue;
      ChargedObligation ParamCharge = Charge;
      ParamCharge.Origin = ChargeOrigin::ApiFallback;
      ParamCharge.Param = Param;
      ParamCharge.Counts = addRow(TrustedRow);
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
