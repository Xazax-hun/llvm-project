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
#include "llvm/Support/SHA256.h"
#include <cassert>
#include <map>
#include <set>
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
  case Mechanism::FlowNullability:
  case Mechanism::DeclaredNonNull:
  case Mechanism::ConstantIndex:
  case Mechanism::LifetimeSafety:
  case Mechanism::WebKitRefCounted:
  case Mechanism::OwnerInvariant:
  case Mechanism::StaticStorage:
  case Mechanism::OwnStorage:
  case Mechanism::UncheckedAnnotation:
  case Mechanism::LifetimeBound:
    return Verdict::Discharged;
  case Mechanism::WebKitChecked:
  case Mechanism::Sanitizer:
  case Mechanism::Trapv:
  case Mechanism::Hardening:
    return Verdict::Trapped;
  case Mechanism::SafeBuffersOptOut:
    return Verdict::Suppressed;
  case Mechanism::Exported:
    return Verdict::Exported;
  }
  llvm_unreachable("unknown Mechanism");
}

bool ssaf::trustsAnnotation(Mechanism M) {
  return M == Mechanism::OwnerInvariant ||
         M == Mechanism::UncheckedAnnotation || M == Mechanism::LifetimeBound;
}

bool ssaf::isConditional(Mechanism M) {
  return llvm::is_contained(ConditionalMechanisms, M);
}

/// \returns how favorable \p V is to the code: a discharged or trapped
/// obligation has no undefined behavior, a suppressed one is at least known.
static unsigned rank(Verdict V) {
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

Verdict
Obligation::getVerdict(llvm::function_ref<bool(Mechanism)> InForce) const {
  Verdict Result = getVerdict();
  if (By != Mechanism::None)
    return Result;
  for (const ConditionalVerdict &C : Conditional)
    if (InForce(C.By) && rank(C.getVerdict()) > rank(Result))
      Result = C.getVerdict();
  return Result;
}

/// Records in \p Conditional, sorted by mechanism, what the conditional
/// mechanism \p M, not yet recorded, decides.
static void addConditionalVerdict(std::vector<ConditionalVerdict> &Conditional,
                                  Mechanism M, bool Suppressed) {
  auto It = llvm::lower_bound(
      Conditional, M,
      [](const ConditionalVerdict &C, Mechanism M) { return C.By < M; });
  assert(isConditional(M) && "only conditional mechanisms are recorded");
  assert((It == Conditional.end() || It->By != M) &&
         "a mechanism decides an obligation once");
  Conditional.insert(It, ConditionalVerdict{M, Suppressed});
}

void Obligation::addConditional(Mechanism M, bool Suppressed) {
  addConditionalVerdict(Conditional, M, Suppressed);
}

void CallArgument::addConditional(Mechanism M, bool Suppressed) {
  addConditionalVerdict(Conditional, M, Suppressed);
}

llvm::StringRef ssaf::toString(Verdict V) {
  switch (V) {
  case Verdict::Unsafe:
    return "unsafe";
  case Verdict::Discharged:
    return "discharged";
  case Verdict::Trapped:
    return "trapped";
  case Verdict::Suppressed:
    return "suppressed";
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
  case Mechanism::FlowNullability:
    return "flow-nullability";
  case Mechanism::DeclaredNonNull:
    return "declared-non-null";
  case Mechanism::ConstantIndex:
    return "constant-index";
  case Mechanism::Sanitizer:
    return "sanitizer";
  case Mechanism::Trapv:
    return "trapv";
  case Mechanism::Hardening:
    return "hardening";
  case Mechanism::SafeBuffersOptOut:
    return "safe-buffers-opt-out";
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
  case Mechanism::LifetimeBound:
    return "lifetimebound";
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
  case ExportKind::Contract:
    return "contract";
  case ExportKind::Into:
    return "into";
  }
  llvm_unreachable("unknown ExportKind");
}

std::optional<ExportKind> ssaf::exportKindFromString(llvm::StringRef Name) {
  return llvm::StringSwitch<std::optional<ExportKind>>(Name)
      .Case("argument", ExportKind::Argument)
      .Case("opaque", ExportKind::Opaque)
      .Case("contract", ExportKind::Contract)
      .Case("into", ExportKind::Into)
      .Default(std::nullopt);
}

llvm::StringRef ssaf::toString(CallKind K) {
  switch (K) {
  case CallKind::Direct:
    return "direct";
  case CallKind::Virtual:
    return "virtual";
  case CallKind::Operator:
    return "operator";
  case CallKind::Constructor:
    return "constructor";
  case CallKind::Indirect:
    return "indirect";
  }
  llvm_unreachable("unknown CallKind");
}

std::optional<CallKind> ssaf::callKindFromString(llvm::StringRef Name) {
  return llvm::StringSwitch<std::optional<CallKind>>(Name)
      .Case("direct", CallKind::Direct)
      .Case("virtual", CallKind::Virtual)
      .Case("operator", CallKind::Operator)
      .Case("constructor", CallKind::Constructor)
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
      .Case("flow-nullability", Mechanism::FlowNullability)
      .Case("declared-non-null", Mechanism::DeclaredNonNull)
      .Case("constant-index", Mechanism::ConstantIndex)
      .Case("sanitizer", Mechanism::Sanitizer)
      .Case("trapv", Mechanism::Trapv)
      .Case("hardening", Mechanism::Hardening)
      .Case("safe-buffers-opt-out", Mechanism::SafeBuffersOptOut)
      .Case("lifetime-safety", Mechanism::LifetimeSafety)
      .Case("webkit-ref-counted", Mechanism::WebKitRefCounted)
      .Case("webkit-checked", Mechanism::WebKitChecked)
      .Case("owner-invariant", Mechanism::OwnerInvariant)
      .Case("static-storage", Mechanism::StaticStorage)
      .Case("own-storage", Mechanism::OwnStorage)
      .Case("unchecked-annotation", Mechanism::UncheckedAnnotation)
      .Case("lifetimebound", Mechanism::LifetimeBound)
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

llvm::StringRef ssaf::toString(AnnotationCheck C) {
  switch (C) {
  case AnnotationCheck::Checked:
    return "checked";
  case AnnotationCheck::NotAnalyzed:
    return "not-analyzed";
  case AnnotationCheck::Disabled:
    return "disabled";
  case AnnotationCheck::Fired:
    return "fired";
  case AnnotationCheck::Violated:
    return "violated";
  }
  llvm_unreachable("unknown AnnotationCheck");
}

AnnotationCheck ssaf::mergeAnnotationCheck(AnnotationCheck A,
                                           AnnotationCheck B) {
  auto IsViolated = [](AnnotationCheck C) {
    return C == AnnotationCheck::Fired || C == AnnotationCheck::Violated;
  };
  if (!IsViolated(A) && !IsViolated(B) &&
      (A == AnnotationCheck::Checked || B == AnnotationCheck::Checked))
    return AnnotationCheck::Checked;
  return std::max(A, B);
}

std::optional<AnnotationCheck>
ssaf::annotationCheckFromString(llvm::StringRef Name) {
  return llvm::StringSwitch<std::optional<AnnotationCheck>>(Name)
      .Case("checked", AnnotationCheck::Checked)
      .Case("not-analyzed", AnnotationCheck::NotAnalyzed)
      .Case("disabled", AnnotationCheck::Disabled)
      .Case("fired", AnnotationCheck::Fired)
      .Case("violated", AnnotationCheck::Violated)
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
    return Conditional.empty() ? 0 : 2;
  case Verdict::Suppressed:
    return 1;
  case Verdict::Trapped:
    return 3;
  case Verdict::Discharged:
    return 4;
  }
  llvm_unreachable("unknown Verdict");
}

void ssaf::mergeVerdict(
    Mechanism &By, std::vector<ConditionalVerdict> &Conditional,
    Mechanism OtherBy,
    const std::vector<ConditionalVerdict> &OtherConditional) {
  unsigned Mine = getMergeRank(By, Conditional);
  unsigned Theirs = getMergeRank(OtherBy, OtherConditional);
  if (std::min(Mine, Theirs) == 1 && std::max(Mine, Theirs) == 2) {
    // Suppressed whatever is in force, unsafe unless the mechanisms are.
    if (Mine == 1)
      Conditional = OtherConditional;
    for (ConditionalVerdict &C : Conditional)
      C.Suppressed = true;
    By = Mechanism::None;
    return;
  }
  if (Theirs < Mine) {
    By = OtherBy;
    Conditional = OtherConditional;
    return;
  }
  if (Theirs > Mine)
    return;
  if (Mine != 2) {
    By = std::min(By, OtherBy);
    return;
  }
  std::vector<ConditionalVerdict> Both;
  for (const ConditionalVerdict &C : Conditional) {
    auto It = llvm::find_if(OtherConditional, [&](const ConditionalVerdict &O) {
      return O.By == C.By;
    });
    if (It != OtherConditional.end())
      Both.push_back({C.By, C.Suppressed || It->Suppressed});
  }
  Conditional = std::move(Both);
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
/// that the result does not depend on which is linked first.
auto callKey(const CallSite &C) {
  return std::make_tuple(C.File, C.Line, C.Column, C.Expansion, C.Ordinal,
                         C.Callee);
}

/// \returns the callee whose `lifetimebound` the Argument export \p O
/// relies on, if it is one that does.
std::optional<EntityId> getExportTrusts(const Obligation &O) {
  if (O.By != Mechanism::Exported || O.Export != ExportKind::Argument)
    return std::nullopt;
  return O.Trusts;
}

void mergeExport(Obligation &Into, const Obligation &From);

void mergeObligation(Obligation &Into, const Obligation &From) {
  std::optional<EntityId> IntoExportTrusts = getExportTrusts(Into);
  std::optional<EntityId> FromExportTrusts = getExportTrusts(From);
  bool LifetimeBoundConflict = Into.By == Mechanism::LifetimeBound &&
                               From.By == Mechanism::LifetimeBound &&
                               Into.Trusts != From.Trusts;
  mergeExport(Into, From);
  // Copies proven trusting different callees: the merged one would trust
  // only one of them, so it is proven by neither.
  if (LifetimeBoundConflict) {
    Into.By = Mechanism::None;
    Into.Trusts = std::nullopt;
  }
  // An Argument export relying on a callee's `lifetimebound` in either copy
  // relies on it; on different callees in the copies, it is Opaque, as
  // trusting one of them does not make it an Argument export.
  if (Into.By == Mechanism::Exported) {
    Into.Trusts = std::nullopt;
    if (Into.Export == ExportKind::Argument) {
      if (IntoExportTrusts && FromExportTrusts &&
          *IntoExportTrusts != *FromExportTrusts)
        Into.Export = ExportKind::Opaque;
      else
        Into.Trusts = IntoExportTrusts ? IntoExportTrusts : FromExportTrusts;
    }
  }
}

void mergeExport(Obligation &Into, const Obligation &From) {
  bool IntoExported = Into.By == Mechanism::Exported;
  bool FromExported = From.By == Mechanism::Exported;
  unsigned IntoRank = getMergeRank(Into.By, Into.Conditional);
  unsigned FromRank = getMergeRank(From.By, From.Conditional);
  Mechanism IntoBy = Into.By;
  mergeVerdict(Into.By, Into.Conditional, From.By, From.Conditional);
  Into.Trusts = mergeTrusts(Into.By, IntoBy, Into.Trusts, From.By, From.Trusts);
  // The merged verdict relies on what the copy it comes from relies on;
  // conservatively, on what either relies on if they decide alike.
  if (getVerdict(Into.By) == Verdict::Unsafe) {
    Into.Assumes.clear();
  } else if (FromRank < IntoRank) {
    Into.Assumes = From.Assumes;
  } else if (FromRank == IntoRank) {
    llvm::append_range(Into.Assumes, From.Assumes);
    llvm::sort(Into.Assumes);
    Into.Assumes.erase(llvm::unique(Into.Assumes), Into.Assumes.end());
  }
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
}

bool knowsNothing(const CallArgument &A) {
  return A.Lifetime == Mechanism::None && A.Conditional.empty() &&
         A.Escape == Mechanism::None && A.Into == Mechanism::None &&
         !A.Forwards;
}

void mergeCall(CallSite &Into, const CallSite &From) {
  // Deterministically, whichever copy comes first.
  if (From.ContractOrdinal &&
      (!Into.ContractOrdinal || *From.ContractOrdinal < *Into.ContractOrdinal))
    Into.ContractOrdinal = From.ContractOrdinal;
  // A copy that knows the callee less (a virtual call, an indirect one
  // still less) is the worse; otherwise, deterministically, the larger kind.
  auto KnowsLess = [](CallKind K) {
    switch (K) {
    case CallKind::Indirect:
      return 2;
    case CallKind::Virtual:
      return 1;
    case CallKind::Direct:
    case CallKind::Operator:
    case CallKind::Constructor:
      return 0;
    }
    llvm_unreachable("unknown CallKind");
  };
  if (std::pair(KnowsLess(From.Kind), From.Kind) >
      std::pair(KnowsLess(Into.Kind), Into.Kind))
    Into.Kind = From.Kind;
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
  // A copy that records no obligations for an unresolved callee sees its
  // definition: the whole-program step finds it too.
  std::map<decltype(obligationKey(std::declval<Obligation>())), Obligation>
      Unresolved;
  for (Obligation &O : Into.IfUnresolved)
    Unresolved.emplace(obligationKey(O), std::move(O));
  for (const Obligation &O : From.IfUnresolved) {
    auto [It, Inserted] = Unresolved.try_emplace(obligationKey(O), O);
    if (!Inserted)
      mergeObligation(It->second, O);
  }
  Into.IfUnresolved.clear();
  for (auto &[Key, O] : Unresolved)
    Into.IfUnresolved.push_back(std::move(O));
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
    for (Obligation &O : C.IfUnresolved)
      O.File = Files.IntoMap[O.File];
    Calls.emplace(callKey(C), std::move(C));
  }
  for (CallSite C : From.Calls) {
    C.File = Files.FromMap[C.File];
    for (Obligation &O : C.IfUnresolved)
      O.File = Files.FromMap[O.File];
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
    for (CheckedAnnotation &A : I.Annotations)
      setCandidates(A.At, A.AtElsewhere,
                    candidates(A.At, A.AtElsewhere, &Files.IntoMap));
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
    llvm::append_range(I.TrustedParams, D.TrustedParams);
    llvm::sort(I.TrustedParams);
    I.TrustedParams.erase(llvm::unique(I.TrustedParams), I.TrustedParams.end());
    // The copies of a definition checked the same annotation.
    std::vector<CheckedAnnotation> Annotations;
    auto II = I.Annotations.begin(), IE = I.Annotations.end();
    auto DI = D.Annotations.begin(), DE = D.Annotations.end();
    while (II != IE || DI != DE) {
      if (DI == DE || (II != IE && II->key() < DI->key())) {
        Annotations.push_back(*II++);
        continue;
      }
      CheckedAnnotation A = *DI;
      std::vector<DeclarationLocation> At =
          candidates(DI->At, DI->AtElsewhere, &Files.FromMap);
      if (II != IE && II->key() == DI->key()) {
        llvm::append_range(At, candidates(II->At, II->AtElsewhere, nullptr));
        A.Check = mergeAnnotationCheck(II->Check, DI->Check);
        ++II;
      }
      setCandidates(A.At, A.AtElsewhere, std::move(At));
      Annotations.push_back(std::move(A));
      ++DI;
    }
    I.Annotations = std::move(Annotations);
  }

  // The copies of one entity have the same name; keep the smaller if they
  // do not, so the result does not depend on the order, and the files they
  // are named in.
  std::set<unsigned> NameFiles;
  for (auto [S, Map] : {std::pair{&std::as_const(Into), &Files.IntoMap},
                        std::pair{&From, &Files.FromMap}}) {
    if (S->NameFile)
      NameFiles.insert((*Map)[*S->NameFile]);
    for (unsigned F : S->NameFilesElsewhere)
      NameFiles.insert((*Map)[F]);
  }
  if (Into.ReadableName.empty() ||
      (!From.ReadableName.empty() && From.ReadableName < Into.ReadableName))
    Into.ReadableName = From.ReadableName;
  Into.NameFile = std::nullopt;
  Into.NameFilesElsewhere.clear();
  if (!NameFiles.empty()) {
    Into.NameFile = *NameFiles.begin();
    Into.NameFilesElsewhere.assign(std::next(NameFiles.begin()),
                                   NameFiles.end());
  }
  Into.Internal |= From.Internal;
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
  for (NullabilityView &V : Into.Views)
    if (V.At)
      V.At->File = Files.IntoMap[V.At->File];
  for (NullabilityView V : From.Views) {
    if (V.At)
      V.At->File = Files.FromMap[V.At->File];
    Into.Views.push_back(std::move(V));
  }
  llvm::sort(Into.Views);
  Into.Views.erase(llvm::unique(Into.Views), Into.Views.end());
  for (DeclarationLocation &D : Into.OpenNonNull)
    D.File = Files.IntoMap[D.File];
  for (DeclarationLocation D : From.OpenNonNull) {
    D.File = Files.FromMap[D.File];
    Into.OpenNonNull.push_back(D);
  }
  llvm::sort(Into.OpenNonNull);
  Into.OpenNonNull.erase(llvm::unique(Into.OpenNonNull),
                         Into.OpenNonNull.end());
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
