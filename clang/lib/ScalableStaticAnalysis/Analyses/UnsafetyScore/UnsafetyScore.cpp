//===- UnsafetyScore.cpp --------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/SHA256.h"
#include <algorithm>
#include <cassert>
#include <map>
#include <tuple>

using namespace clang;
using namespace ssaf;

std::string ssaf::getFileEntityUSR(llvm::StringRef Path) {
  std::array<uint8_t, 32> Hash =
      llvm::SHA256::hash(llvm::arrayRefFromStringRef(Path));
  return (FileEntityUSRPrefix +
          llvm::toHex(llvm::ArrayRef(Hash).take_front(16), /*LowerCase=*/true))
      .str();
}

std::string ssaf::getCodeEntityUSR(llvm::StringRef Where) {
  std::array<uint8_t, 32> Hash =
      llvm::SHA256::hash(llvm::arrayRefFromStringRef(Where));
  return (CodeEntityUSRPrefix +
          llvm::toHex(llvm::ArrayRef(Hash).take_front(16), /*LowerCase=*/true))
      .str();
}

llvm::StringRef ssaf::toString(ObligationCategory C) {
  switch (C) {
  case ObligationCategory::Null:
    return "null";
  case ObligationCategory::Lifetime:
    return "lifetime";
  case ObligationCategory::Bounds:
    return "bounds";
  case ObligationCategory::Overflow:
    return "overflow";
  case ObligationCategory::DivByZero:
    return "div-by-zero";
  case ObligationCategory::Shift:
    return "shift";
  case ObligationCategory::Cast:
    return "cast";
  case ObligationCategory::Conversion:
    return "conversion";
  case ObligationCategory::Precondition:
    return "precondition";
  case ObligationCategory::Union:
    return "union";
  case ObligationCategory::Escape:
    return "escape";
  }
  llvm_unreachable("unknown ObligationCategory");
}

bool ssaf::isCallerOnly(ObligationCategory C) {
  switch (C) {
  case ObligationCategory::Lifetime:
  case ObligationCategory::Bounds:
  case ObligationCategory::Cast:
  case ObligationCategory::Union:
  case ObligationCategory::Escape:
    return true;
  case ObligationCategory::Null:
  case ObligationCategory::Overflow:
  case ObligationCategory::DivByZero:
  case ObligationCategory::Shift:
  case ObligationCategory::Conversion:
  case ObligationCategory::Precondition:
    return false;
  }
  llvm_unreachable("unknown ObligationCategory");
}

bool ssaf::isExportedForObject(ObligationCategory C) {
  return C == ObligationCategory::Cast || C == ObligationCategory::Union;
}

Verdict ssaf::getVerdict(Mechanism M) {
  switch (M) {
  case Mechanism::None:
    return Verdict::Unsafe;
  case Mechanism::KnownNonNull:
  case Mechanism::ConstantIndex:
  case Mechanism::LifetimeSafety:
  case Mechanism::WebKitRefCounted:
  case Mechanism::OwnerInvariant:
  case Mechanism::StaticStorage:
  case Mechanism::OwnStorage:
  case Mechanism::UncheckedAnnotation:
    return Verdict::Discharged;
  case Mechanism::WebKitChecked:
  case Mechanism::Sanitizer:
  case Mechanism::Trapv:
  case Mechanism::Hardening:
    return Verdict::Trapped;
  case Mechanism::Exported:
    return Verdict::Exported;
  }
  llvm_unreachable("unknown Mechanism");
}

bool ssaf::trustsAnnotation(Mechanism M) {
  return M == Mechanism::OwnerInvariant || M == Mechanism::UncheckedAnnotation;
}

bool ssaf::isConditional(Mechanism M) {
  return llvm::is_contained(ConditionalMechanisms, M);
}

Verdict
Obligation::getVerdict(llvm::function_ref<bool(Mechanism)> InForce) const {
  Verdict Result = getVerdict();
  if (By != Mechanism::None)
    return Result;
  // A discharged or trapped obligation has no undefined behavior.
  for (const ConditionalVerdict &C : Conditional)
    if (InForce(C.By))
      return C.getVerdict();
  return Result;
}

/// Records in \p Conditional, sorted by mechanism, what the conditional
/// mechanism \p M, not yet recorded, decides.
static void addConditionalVerdict(std::vector<ConditionalVerdict> &Conditional,
                                  Mechanism M) {
  auto It = llvm::lower_bound(
      Conditional, M,
      [](const ConditionalVerdict &C, Mechanism M) { return C.By < M; });
  assert(isConditional(M) && "only conditional mechanisms are recorded");
  assert((It == Conditional.end() || It->By != M) &&
         "a mechanism decides an obligation once");
  Conditional.insert(It, ConditionalVerdict{M});
}

void Obligation::addConditional(Mechanism M) {
  addConditionalVerdict(Conditional, M);
}

void CallArgument::addConditional(Mechanism M) {
  addConditionalVerdict(Conditional, M);
}

llvm::StringRef ssaf::toString(Verdict V) {
  switch (V) {
  case Verdict::Unsafe:
    return "unsafe";
  case Verdict::Discharged:
    return "discharged";
  case Verdict::Trapped:
    return "trapped";
  case Verdict::Exported:
    return "exported";
  }
  llvm_unreachable("unknown Verdict");
}

llvm::StringRef ssaf::toString(Mechanism M) {
  switch (M) {
  case Mechanism::None:
    return "none";
  case Mechanism::KnownNonNull:
    return "known-non-null";
  case Mechanism::ConstantIndex:
    return "constant-index";
  case Mechanism::Sanitizer:
    return "sanitizer";
  case Mechanism::Trapv:
    return "trapv";
  case Mechanism::Hardening:
    return "hardening";
  case Mechanism::LifetimeSafety:
    return "lifetime-safety";
  case Mechanism::WebKitRefCounted:
    return "webkit-ref-counted";
  case Mechanism::WebKitChecked:
    return "webkit-checked";
  case Mechanism::OwnerInvariant:
    return "owner-invariant";
  case Mechanism::StaticStorage:
    return "static-storage";
  case Mechanism::OwnStorage:
    return "own-storage";
  case Mechanism::UncheckedAnnotation:
    return "unchecked-annotation";
  case Mechanism::Exported:
    return "exported";
  }
  llvm_unreachable("unknown Mechanism");
}

llvm::StringRef ssaf::toString(ExportKind K) {
  switch (K) {
  case ExportKind::Argument:
    return "argument";
  case ExportKind::Opaque:
    return "opaque";
  case ExportKind::Into:
    return "into";
  }
  llvm_unreachable("unknown ExportKind");
}

std::optional<ExportKind> ssaf::exportKindFromString(llvm::StringRef Name) {
  return llvm::StringSwitch<std::optional<ExportKind>>(Name)
      .Case("argument", ExportKind::Argument)
      .Case("opaque", ExportKind::Opaque)
      .Case("into", ExportKind::Into)
      .Default(std::nullopt);
}

llvm::StringRef ssaf::toString(UnknownArgument K) {
  switch (K) {
  case UnknownArgument::Pointer:
    return "pointer";
  case UnknownArgument::Reference:
    return "reference";
  }
  llvm_unreachable("unknown UnknownArgument");
}

std::optional<UnknownArgument>
ssaf::unknownArgumentFromString(llvm::StringRef Name) {
  return llvm::StringSwitch<std::optional<UnknownArgument>>(Name)
      .Case("pointer", UnknownArgument::Pointer)
      .Case("reference", UnknownArgument::Reference)
      .Default(std::nullopt);
}

llvm::StringRef ssaf::toString(CallKind K) {
  switch (K) {
  case CallKind::Direct:
    return "direct";
  case CallKind::Virtual:
    return "virtual";
  case CallKind::Indirect:
    return "indirect";
  }
  llvm_unreachable("unknown CallKind");
}

std::optional<CallKind> ssaf::callKindFromString(llvm::StringRef Name) {
  return llvm::StringSwitch<std::optional<CallKind>>(Name)
      .Case("direct", CallKind::Direct)
      .Case("virtual", CallKind::Virtual)
      .Case("indirect", CallKind::Indirect)
      .Default(std::nullopt);
}

std::optional<ObligationCategory>
ssaf::categoryFromString(llvm::StringRef Name) {
  return llvm::StringSwitch<std::optional<ObligationCategory>>(Name)
      .Case("null", ObligationCategory::Null)
      .Case("lifetime", ObligationCategory::Lifetime)
      .Case("bounds", ObligationCategory::Bounds)
      .Case("overflow", ObligationCategory::Overflow)
      .Case("div-by-zero", ObligationCategory::DivByZero)
      .Case("shift", ObligationCategory::Shift)
      .Case("cast", ObligationCategory::Cast)
      .Case("conversion", ObligationCategory::Conversion)
      .Case("precondition", ObligationCategory::Precondition)
      .Case("union", ObligationCategory::Union)
      .Case("escape", ObligationCategory::Escape)
      .Default(std::nullopt);
}

std::optional<Mechanism> ssaf::mechanismFromString(llvm::StringRef Name) {
  return llvm::StringSwitch<std::optional<Mechanism>>(Name)
      .Case("none", Mechanism::None)
      .Case("known-non-null", Mechanism::KnownNonNull)
      .Case("constant-index", Mechanism::ConstantIndex)
      .Case("sanitizer", Mechanism::Sanitizer)
      .Case("trapv", Mechanism::Trapv)
      .Case("hardening", Mechanism::Hardening)
      .Case("lifetime-safety", Mechanism::LifetimeSafety)
      .Case("webkit-ref-counted", Mechanism::WebKitRefCounted)
      .Case("webkit-checked", Mechanism::WebKitChecked)
      .Case("owner-invariant", Mechanism::OwnerInvariant)
      .Case("static-storage", Mechanism::StaticStorage)
      .Case("own-storage", Mechanism::OwnStorage)
      .Case("unchecked-annotation", Mechanism::UncheckedAnnotation)
      .Case("exported", Mechanism::Exported)
      .Default(std::nullopt);
}

llvm::StringRef ssaf::toString(FunctionVisibility V) {
  switch (V) {
  case FunctionVisibility::Internal:
    return "internal";
  case FunctionVisibility::Discardable:
    return "discardable";
  case FunctionVisibility::External:
    return "external";
  }
  llvm_unreachable("unknown FunctionVisibility");
}

std::optional<FunctionVisibility>
ssaf::visibilityFromString(llvm::StringRef Name) {
  return llvm::StringSwitch<std::optional<FunctionVisibility>>(Name)
      .Case("internal", FunctionVisibility::Internal)
      .Case("discardable", FunctionVisibility::Discardable)
      .Case("external", FunctionVisibility::External)
      .Default(std::nullopt);
}

llvm::StringRef ssaf::toString(SystemRootKind K) {
  switch (K) {
  case SystemRootKind::Sysroot:
    return "sysroot";
  case SystemRootKind::Builtin:
    return "builtin";
  case SystemRootKind::ToolchainLibcxx:
    return "toolchain-libcxx";
  case SystemRootKind::Driver:
    return "driver";
  case SystemRootKind::Given:
    return "given";
  }
  llvm_unreachable("unknown SystemRootKind");
}

std::optional<SystemRootKind>
ssaf::systemRootKindFromString(llvm::StringRef Name) {
  return llvm::StringSwitch<std::optional<SystemRootKind>>(Name)
      .Case("sysroot", SystemRootKind::Sysroot)
      .Case("builtin", SystemRootKind::Builtin)
      .Case("toolchain-libcxx", SystemRootKind::ToolchainLibcxx)
      .Case("driver", SystemRootKind::Driver)
      .Case("given", SystemRootKind::Given)
      .Default(std::nullopt);
}

llvm::StringRef ssaf::toString(AnnotationKind K) {
  switch (K) {
  case AnnotationKind::NoEscape:
    return "noescape";
  case AnnotationKind::LifetimeBound:
    return "lifetimebound";
  }
  llvm_unreachable("unknown AnnotationKind");
}

std::optional<AnnotationKind>
ssaf::annotationKindFromString(llvm::StringRef Name) {
  return llvm::StringSwitch<std::optional<AnnotationKind>>(Name)
      .Case("noescape", AnnotationKind::NoEscape)
      .Case("lifetimebound", AnnotationKind::LifetimeBound)
      .Default(std::nullopt);
}

//===----------------------------------------------------------------------===//
// Merging copies
//===----------------------------------------------------------------------===//

/// \returns how favorable a verdict is when copies are merged: the worse copy
/// is the one of lower rank.
unsigned
ssaf::getMergeRank(Mechanism By,
                   const std::vector<ConditionalVerdict> &Conditional) {
  switch (getVerdict(By)) {
  case Verdict::Unsafe:
  case Verdict::Exported:
    return Conditional.empty() ? 0 : 1;
  case Verdict::Trapped:
    return 2;
  case Verdict::Discharged:
    return 3;
  }
  llvm_unreachable("unknown Verdict");
}

void ssaf::mergeVerdict(
    Mechanism &By, std::vector<ConditionalVerdict> &Conditional,
    Mechanism OtherBy,
    const std::vector<ConditionalVerdict> &OtherConditional) {
  unsigned Mine = getMergeRank(By, Conditional);
  unsigned Theirs = getMergeRank(OtherBy, OtherConditional);
  if (Theirs < Mine) {
    By = OtherBy;
    Conditional = OtherConditional;
    return;
  }
  if (Theirs > Mine)
    return;
  if (Mine != 1) {
    By = std::min(By, OtherBy);
    return;
  }
  std::vector<ConditionalVerdict> Both;
  for (const ConditionalVerdict &C : Conditional) {
    auto It = llvm::find_if(OtherConditional, [&](const ConditionalVerdict &O) {
      return O.By == C.By;
    });
    if (It != OtherConditional.end())
      Both.push_back(C);
  }
  Conditional = std::move(Both);
}

ObligationCategory ExportCounts::getCategory(Slot S) {
  switch (S) {
  case LifetimeArgument:
  case LifetimeOpaque:
    return ObligationCategory::Lifetime;
  case Bounds:
    return ObligationCategory::Bounds;
  case Cast:
    return ObligationCategory::Cast;
  case Union:
    return ObligationCategory::Union;
  case EscapeArgument:
  case EscapeOpaque:
  case EscapeInto:
    return ObligationCategory::Escape;
  case NumSlots:
    break;
  }
  llvm_unreachable("unknown Slot");
}

std::optional<ExportCounts::Slot> ExportCounts::getSlot(ObligationCategory C,
                                                        ExportKind K) {
  bool Argument = K == ExportKind::Argument;
  if (K == ExportKind::Into)
    return C == ObligationCategory::Escape ? std::optional(EscapeInto)
                                           : std::nullopt;
  switch (C) {
  case ObligationCategory::Lifetime:
    return Argument ? LifetimeArgument : LifetimeOpaque;
  case ObligationCategory::Bounds:
    return Bounds;
  case ObligationCategory::Cast:
    return Cast;
  case ObligationCategory::Union:
    return Union;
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
  case Bounds:
    return "bounds";
  case Cast:
    return "cast";
  case Union:
    return "union";
  case EscapeArgument:
    return "escape";
  case EscapeOpaque:
    return "escape-opaque";
  case EscapeInto:
    return "escape-into";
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

std::optional<EntityId> ssaf::mergeTrusts(Mechanism By, Mechanism IntoBy,
                                          std::optional<EntityId> Into,
                                          Mechanism FromBy,
                                          std::optional<EntityId> From) {
  if (By == Mechanism::Exported)
    return std::nullopt;
  if (!trustsAnnotation(By))
    return std::nullopt;
  if (IntoBy != By)
    Into = std::nullopt;
  if (FromBy != By)
    From = std::nullopt;
  if (!Into || !From)
    return Into ? Into : From;
  return std::min(*Into, *From);
}

namespace {
/// Rewrites the file indices of summaries into those of a merged file list,
/// sorted by entity (the paths are in the summaries of the files).
struct FileMerger {
  std::vector<EntityId> Files;
  std::vector<unsigned> IntoMap, FromMap;

  FileMerger(const std::vector<EntityId> &Into,
             const std::vector<EntityId> &From) {
    std::map<EntityId, unsigned> Ids;
    for (EntityId F : Into)
      Ids.try_emplace(F, 0);
    for (EntityId F : From)
      Ids.try_emplace(F, 0);
    for (auto &[Id, Index] : Ids) {
      Index = Files.size();
      Files.push_back(Id);
    }
    for (EntityId F : Into)
      IntoMap.push_back(Ids.at(F));
    for (EntityId F : From)
      FromMap.push_back(Ids.at(F));
  }
};

/// \returns the location \p L and its candidates in other files
/// \p Elsewhere, their files rewritten with \p Map if it is not null.
std::vector<DeclarationLocation>
candidates(const DeclarationLocation &L,
           const std::vector<DeclarationLocation> &Elsewhere,
           const std::vector<unsigned> *Map) {
  std::vector<DeclarationLocation> Result{L};
  llvm::append_range(Result, Elsewhere);
  if (Map)
    for (DeclarationLocation &C : Result)
      C.File = (*Map)[C.File];
  return Result;
}

/// Keeps of \p Candidates the first in each file, by line, column and
/// expansion: that in the first file (by entity) as \p L, the others as
/// \p Elsewhere, sorted. Which file is first is up to the whole-program
/// step, which knows the paths.
void setCandidates(DeclarationLocation &L,
                   std::vector<DeclarationLocation> &Elsewhere,
                   std::vector<DeclarationLocation> Candidates) {
  assert(!Candidates.empty() && "no location");
  llvm::sort(Candidates);
  Candidates.erase(llvm::unique(Candidates,
                                [](const DeclarationLocation &A,
                                   const DeclarationLocation &B) {
                                  return A.File == B.File;
                                }),
                   Candidates.end());
  L = Candidates.front();
  Elsewhere.assign(std::next(Candidates.begin()), Candidates.end());
}

auto obligationKey(const Obligation &O) {
  return std::make_tuple(O.File, O.Line, O.Column, O.Expansion, O.Ordinal,
                         O.Category);
}

/// The callee is part of the key: copies of a call of a function with
/// internal linkage call different entities, which stay separate calls so
/// that the result does not depend on which is linked first. A call of a
/// metric-only summary is located by its position alone: its file is that
/// of the contributor, which copies that do not see its definition (only a
/// declaration whose default arguments make calls) do not know.
auto callKey(const CallSite &C) {
  bool Located = C.Line || C.Column;
  return std::make_tuple(Located ? C.File : 0, C.Line, C.Column, C.Expansion,
                         C.Ordinal, C.Callee);
}

void mergeObligation(Obligation &Into, const Obligation &From) {
  bool IntoExported = Into.By == Mechanism::Exported;
  bool FromExported = From.By == Mechanism::Exported;
  Mechanism IntoBy = Into.By;
  mergeVerdict(Into.By, Into.Conditional, From.By, From.Conditional);
  Into.Trusts = mergeTrusts(Into.By, IntoBy, Into.Trusts, From.By, From.Trusts);
  if (Into.By != Mechanism::Exported) {
    Into.Export = ExportKind::Argument;
    Into.Param = std::nullopt;
    Into.Params.clear();
    return;
  }
  // The exported copy is the worse: it is how the obligation is exported.
  if (!IntoExported) {
    Into.Export = From.Export;
    Into.Param = From.Param;
    Into.Params = From.Params;
    return;
  }
  if (!FromExported ||
      (Into.Param == From.Param && From.Export != ExportKind::Opaque))
    return;
  // Opaque, depending on what either copy depends on.
  if (Into.Param != From.Param || !Into.Param) {
    std::vector<unsigned> Params;
    for (const Obligation *O : {&std::as_const(Into), &From}) {
      if (O->Param)
        Params.push_back(*O->Param);
      llvm::append_range(Params, O->Params);
    }
    llvm::sort(Params);
    Params.erase(llvm::unique(Params), Params.end());
    Into.Param = std::nullopt;
    Into.Params = std::move(Params);
  }
  Into.Export = ExportKind::Opaque;
}

void mergeArgument(CallArgument &Into, const CallArgument *From) {
  static const CallArgument Unknown{0};
  const CallArgument &Other = From ? *From : Unknown;
  std::vector<ConditionalVerdict> None;
  mergeVerdict(Into.Lifetime, Into.Conditional, Other.Lifetime,
               Other.Conditional);
  mergeVerdict(Into.Escape, None, Other.Escape, {});
  mergeVerdict(Into.Into, None, Other.Into, {});
  if (Into.Forwards != Other.Forwards)
    Into.Forwards = std::nullopt;
  Into.ForwardsOpaque =
      Into.Forwards && (Into.ForwardsOpaque || Other.ForwardsOpaque);
  // What a copy that does not see the callee's definition records of what
  // the argument passes is kept (a copy that sees it records nothing): the
  // larger, for a deterministic merge.
  if (Other.IfUnknown &&
      (!Into.IfUnknown || *Into.IfUnknown < *Other.IfUnknown))
    Into.IfUnknown = Other.IfUnknown;
  if (Into.NoEscape != Other.NoEscape)
    Into.NoEscape = std::nullopt;
}

bool knowsNothing(const CallArgument &A) {
  return A.Lifetime == Mechanism::None && A.Conditional.empty() &&
         A.Escape == Mechanism::None && A.Into == Mechanism::None &&
         !A.Forwards && !A.IfUnknown;
}

void mergeCall(CallSite &Into, const CallSite &From) {
  // A copy that knows the callee less (a virtual call, an indirect one
  // still less, as CallKind orders them) is the worse.
  Into.Kind = std::max(Into.Kind, From.Kind);
  // Unlocated copies (see callKey): the first file.
  Into.File = std::min(Into.File, From.File);
  // Both are sorted by parameter; an argument only one copy knows something
  // about is merged with nothing known.
  std::vector<CallArgument> Merged;
  auto I = Into.Arguments.begin(), IE = Into.Arguments.end();
  auto F = From.Arguments.begin(), FE = From.Arguments.end();
  while (I != IE || F != FE) {
    CallArgument A{0};
    if (F == FE || (I != IE && I->Param < F->Param)) {
      A = *I++;
      mergeArgument(A, nullptr);
    } else if (I == IE || F->Param < I->Param) {
      A = *F++;
      mergeArgument(A, nullptr);
    } else {
      A = *I++;
      mergeArgument(A, &*F++);
    }
    if (!knowsNothing(A))
      Merged.push_back(std::move(A));
  }
  Into.Arguments = std::move(Merged);
  // Deterministically, whichever copy comes first.
  if (From.NonNullResult &&
      (!Into.NonNullResult || *From.NonNullResult < *Into.NonNullResult))
    Into.NonNullResult = From.NonNullResult;
}
} // namespace

void ssaf::mergeSummaries(UnsafetyScoreEntitySummary &Into,
                          const UnsafetyScoreEntitySummary &From) {
  // The entity of a file is named by the hash of its path: two paths are two
  // files whose hashes collide, which the link unit cannot tell apart.
  if (Into.FilePath != From.FilePath)
    llvm::reportFatalUsageError(
        llvm::Twine("UnsafetyScore: one file entity has the paths '") +
        Into.FilePath.value_or("") + "' and '" + From.FilePath.value_or("") +
        "' (a hash collision)");
  FileMerger Files(Into.Files, From.Files);

  std::map<decltype(obligationKey(std::declval<Obligation>())), Obligation>
      Obligations;
  for (Obligation O : Into.Obligations) {
    O.File = Files.IntoMap[O.File];
    Obligations.emplace(obligationKey(O), std::move(O));
  }
  for (Obligation O : From.Obligations) {
    O.File = Files.FromMap[O.File];
    auto [It, Inserted] = Obligations.try_emplace(obligationKey(O), O);
    if (!Inserted)
      mergeObligation(It->second, O);
  }

  std::map<decltype(callKey(std::declval<CallSite>())), CallSite> Calls;
  for (CallSite C : Into.Calls) {
    C.File = Files.IntoMap[C.File];
    Calls.emplace(callKey(C), std::move(C));
  }
  for (CallSite C : From.Calls) {
    C.File = Files.FromMap[C.File];
    auto [It, Inserted] = Calls.try_emplace(callKey(C), C);
    if (!Inserted)
      mergeCall(It->second, C);
  }

  if (Into.Definition) {
    FunctionDefinition &I = *Into.Definition;
    DeclarationLocation L;
    setCandidates(L, I.Elsewhere,
                  candidates(I.getLocation(), I.Elsewhere, &Files.IntoMap));
    I.setLocation(L);
  }
  if (From.Definition) {
    const FunctionDefinition &D = *From.Definition;
    std::vector<DeclarationLocation> Locations =
        candidates(D.getLocation(), D.Elsewhere, &Files.FromMap);
    if (Into.Definition) {
      const FunctionDefinition &I = *Into.Definition;
      llvm::append_range(Locations,
                         candidates(I.getLocation(), I.Elsewhere, nullptr));
    } else {
      Into.Definition = D;
      Into.Definition->Annotations.clear();
    }
    FunctionDefinition &I = *Into.Definition;
    DeclarationLocation L;
    setCandidates(L, I.Elsewhere, std::move(Locations));
    I.setLocation(L);
    I.Vis = std::max(I.Vis, D.Vis);
    I.Virtual |= D.Virtual;
    // The copies of a definition are the same code: an annotation any of
    // them trusts is trusted.
    std::vector<CheckedAnnotation> Annotations;
    auto II = I.Annotations.begin(), IE = I.Annotations.end();
    auto DI = D.Annotations.begin(), DE = D.Annotations.end();
    while (II != IE || DI != DE) {
      if (DI == DE || (II != IE && II->key() < DI->key())) {
        Annotations.push_back(*II++);
        continue;
      }
      CheckedAnnotation A = *DI++;
      if (II != IE && II->key() == A.key()) {
        const CheckedAnnotation &B = *II++;
        if (B.Trusted != A.Trusted ? B.Trusted : B.Reason < A.Reason)
          A = B;
      }
      Annotations.push_back(std::move(A));
    }
    I.Annotations = std::move(Annotations);
  }

  // The copies of a definition are the same code, which exports the same
  // obligations: of copies that differ, the larger count of each slot, so
  // that the result does not depend on the order of the merges.
  auto MergeCounts = [](auto &IntoRows, const auto &FromRows) {
    for (const auto &[Key, Row] : FromRows) {
      ExportCounts &Merged = IntoRows[Key];
      for (unsigned S = 0; S < ExportCounts::NumSlots; ++S)
        Merged.Counts[S] = std::max(Merged.Counts[S], Row.Counts[S]);
    }
  };
  MergeCounts(Into.ExportedFor, From.ExportedFor);
  MergeCounts(Into.ExportedForSeveral, From.ExportedForSeveral);
  Into.Internal |= From.Internal;
  // The copies of a body are the same code: of copies that differ, the
  // larger count of each.
  std::map<ObligationTally::Key, uint64_t> Tally;
  for (const std::vector<ObligationTally> *Side :
       {&std::as_const(Into.Tally), &From.Tally})
    for (const ObligationTally &T : *Side) {
      uint64_t &N = Tally[ObligationTally::Key(T.key())];
      N = std::max(N, T.Count);
    }
  Into.Tally.clear();
  for (const auto &[Key, N] : Tally) {
    const auto &[Category, By, Conditional, Trusts, Param] = Key;
    Into.Tally.push_back({Category, By, Conditional, Trusts, Param, N});
  }
  // Their code is the same, so is its entity: the smaller if not, for a
  // deterministic merge.
  if (From.Group && (!Into.Group || *From.Group < *Into.Group))
    Into.Group = From.Group;
  // TranslationUnit is that of a marker entity, which has internal linkage:
  // each translation unit's is its own, never merged. FilePath is the same
  // (checked above).

  Into.Files = std::move(Files.Files);
  Into.Obligations.clear();
  for (auto &[Key, O] : Obligations)
    Into.Obligations.push_back(std::move(O));
  Into.Calls.clear();
  for (auto &[Key, C] : Calls)
    Into.Calls.push_back(std::move(C));
  Into.AddressTaken.insert(Into.AddressTaken.end(), From.AddressTaken.begin(),
                           From.AddressTaken.end());
  llvm::sort(Into.AddressTaken);
  Into.AddressTaken.erase(llvm::unique(Into.AddressTaken),
                          Into.AddressTaken.end());
  for (TrustedDeclaration &D : Into.TrustedDeclarations)
    D.At.File = Files.IntoMap[D.At.File];
  for (TrustedDeclaration D : From.TrustedDeclarations) {
    D.At.File = Files.FromMap[D.At.File];
    Into.TrustedDeclarations.push_back(std::move(D));
  }
  llvm::sort(Into.TrustedDeclarations);
  Into.TrustedDeclarations.erase(llvm::unique(Into.TrustedDeclarations),
                                 Into.TrustedDeclarations.end());
  // Where the class is defined, the same in every copy (the first in each
  // file if not).
  std::vector<DeclarationLocation> Owners;
  if (Into.OwnerInvariant)
    Owners = candidates(*Into.OwnerInvariant, Into.OwnerInvariantElsewhere,
                        &Files.IntoMap);
  if (From.OwnerInvariant)
    llvm::append_range(Owners, candidates(*From.OwnerInvariant,
                                          From.OwnerInvariantElsewhere,
                                          &Files.FromMap));
  if (!Owners.empty()) {
    Into.OwnerInvariant.emplace();
    setCandidates(*Into.OwnerInvariant, Into.OwnerInvariantElsewhere,
                  std::move(Owners));
  }
}

std::optional<ExportCounts::Slot>
ssaf::getCountedSlot(const Obligation &O,
                     const std::optional<FunctionDefinition> &D) {
  if (O.By != Mechanism::Exported)
    return std::nullopt;
  if (O.Category == ObligationCategory::Escape &&
      O.Export == ExportKind::Argument && O.Param && D &&
      llvm::any_of(D->Annotations, [&](const CheckedAnnotation &A) {
        return A.Kind == AnnotationKind::NoEscape && A.Param == *O.Param;
      }))
    return std::nullopt;
  return ExportCounts::getSlot(O.Category, O.Export);
}

std::vector<unsigned> ssaf::makeMetricOnly(UnsafetyScoreEntitySummary &S) {
  // The file of the contributor, which its calls are in.
  std::optional<unsigned> Home;
  if (S.Definition)
    Home = S.Definition->File;
  else if (S.OwnerInvariant)
    Home = S.OwnerInvariant->File;
  else if (!S.Obligations.empty())
    Home = S.Obligations.front().File;
  else if (!S.Calls.empty())
    Home = S.Calls.front().File;

  std::map<ObligationTally::Key, uint64_t> Tally;
  for (const ObligationTally &T : S.Tally)
    Tally[ObligationTally::Key(T.key())] += T.Count;
  for (const Obligation &O : S.Obligations) {
    if (std::optional<ExportCounts::Slot> Slot =
            getCountedSlot(O, S.Definition)) {
      ExportCounts &Row =
          O.Param ? S.ExportedFor[*O.Param] : S.ExportedForSeveral[O.Params];
      Row[*Slot] = llvm::SaturatingAdd(Row[*Slot], uint64_t(1));
      continue;
    }
    std::optional<unsigned> Param =
        O.By == Mechanism::Exported ? O.Param : std::nullopt;
    ++Tally[{O.Category, O.By, O.Conditional, O.Trusts, Param}];
  }
  S.Obligations.clear();
  S.Tally.clear();
  for (const auto &[Key, N] : Tally) {
    const auto &[Category, By, Conditional, Trusts, Param] = Key;
    S.Tally.push_back({Category, By, Conditional, Trusts, Param, N});
  }

  std::vector<unsigned> Kept;
  std::map<unsigned, unsigned> NewIndex;
  auto Keep = [&](unsigned &File) {
    auto [It, Inserted] = NewIndex.try_emplace(File, Kept.size());
    if (Inserted)
      Kept.push_back(File);
    File = It->second;
  };
  auto KeepFileOnly = [&](DeclarationLocation &L) {
    Keep(L.File);
    L.Line = L.Column = 0;
    L.Expansion = 0;
  };
  if (Home)
    Keep(*Home);
  for (CallSite &C : S.Calls) {
    C.File = 0;
    C.Line = C.Column = 0;
    C.Expansion = 0;
  }
  if (S.Definition) {
    DeclarationLocation L = S.Definition->getLocation();
    KeepFileOnly(L);
    S.Definition->setLocation(L);
    llvm::for_each(S.Definition->Elsewhere, KeepFileOnly);
  }
  if (S.OwnerInvariant)
    KeepFileOnly(*S.OwnerInvariant);
  llvm::for_each(S.OwnerInvariantElsewhere, KeepFileOnly);
  for (TrustedDeclaration &D : S.TrustedDeclarations)
    KeepFileOnly(D.At);
  llvm::sort(S.TrustedDeclarations);
  S.TrustedDeclarations.erase(llvm::unique(S.TrustedDeclarations),
                              S.TrustedDeclarations.end());
  if (!S.Files.empty()) {
    std::vector<EntityId> Files;
    for (unsigned F : Kept)
      Files.push_back(S.Files[F]);
    S.Files = std::move(Files);
  }
  return Kept;
}
