//===- UnsafetyScore.cpp --------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Support/ErrorHandling.h"
#include <cassert>
#include <map>
#include <tuple>

using namespace clang;
using namespace ssaf;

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
  }
  llvm_unreachable("unknown ObligationCategory");
}

bool ssaf::isCallerOnly(ObligationCategory C) {
  switch (C) {
  case ObligationCategory::Lifetime:
  case ObligationCategory::Bounds:
  case ObligationCategory::Cast:
  case ObligationCategory::Union:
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

bool ssaf::isConditional(Mechanism M) {
  return M == Mechanism::WebKitRefCounted || M == Mechanism::WebKitChecked;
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
  }
  llvm_unreachable("unknown ExportKind");
}

std::optional<ExportKind> ssaf::exportKindFromString(llvm::StringRef Name) {
  return llvm::StringSwitch<std::optional<ExportKind>>(Name)
      .Case("argument", ExportKind::Argument)
      .Case("opaque", ExportKind::Opaque)
      .Case("contract", ExportKind::Contract)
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
      .Case("safe-buffers-opt-out", Mechanism::SafeBuffersOptOut)
      .Case("lifetime-safety", Mechanism::LifetimeSafety)
      .Case("webkit-ref-counted", Mechanism::WebKitRefCounted)
      .Case("webkit-checked", Mechanism::WebKitChecked)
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

namespace {
/// Rewrites the file indices of summaries into those of a merged file list.
struct FileMerger {
  std::vector<std::string> Files;
  std::vector<unsigned> IntoMap, FromMap;

  FileMerger(const std::vector<std::string> &Into,
             const std::vector<std::string> &From) {
    std::map<std::string, unsigned> Paths;
    for (const std::string &F : Into)
      Paths.try_emplace(F, 0);
    for (const std::string &F : From)
      Paths.try_emplace(F, 0);
    for (auto &[Path, Index] : Paths) {
      Index = Files.size();
      Files.push_back(Path);
    }
    for (const std::string &F : Into)
      IntoMap.push_back(Paths.at(F));
    for (const std::string &F : From)
      FromMap.push_back(Paths.at(F));
  }
};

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

void mergeObligation(Obligation &Into, const Obligation &From) {
  bool BothExported =
      Into.By == Mechanism::Exported && From.By == Mechanism::Exported;
  mergeVerdict(Into.By, Into.Conditional, From.By, From.Conditional);
  if (Into.By != Mechanism::Exported) {
    Into.Export = ExportKind::Argument;
    Into.Param = std::nullopt;
    return;
  }
  if (!BothExported)
    return;
  if (Into.Param != From.Param) {
    Into.Export = ExportKind::Opaque;
    Into.Param = std::nullopt;
  } else if (From.Export == ExportKind::Opaque) {
    Into.Export = ExportKind::Opaque;
  }
}

void mergeArgument(CallArgument &Into, const CallArgument *From) {
  static const CallArgument Unknown{0};
  const CallArgument &Other = From ? *From : Unknown;
  std::vector<ConditionalVerdict> None;
  mergeVerdict(Into.Null, None, Other.Null, {});
  mergeVerdict(Into.Lifetime, Into.Conditional, Other.Lifetime,
               Other.Conditional);
  if (Into.Forwards != Other.Forwards)
    Into.Forwards = std::nullopt;
  Into.Unprotected = std::max(Into.Unprotected, Other.Unprotected);
}

bool knowsNothing(const CallArgument &A) {
  return A.Null == Mechanism::None && A.Lifetime == Mechanism::None &&
         A.Conditional.empty() && !A.Forwards && !A.Unprotected;
}

void mergeCall(CallSite &Into, const CallSite &From) {
  if (!Into.ContractOrdinal)
    Into.ContractOrdinal = From.ContractOrdinal;
  std::map<unsigned, CallArgument> Args;
  for (const CallArgument &A : Into.Arguments)
    Args.emplace(A.Param, A);
  for (const CallArgument &A : From.Arguments)
    Args.try_emplace(A.Param, CallArgument{A.Param});
  for (auto &[Param, A] : Args) {
    auto IsFor = [P = Param](const CallArgument &Arg) {
      return Arg.Param == P;
    };
    auto It = llvm::find_if(From.Arguments, IsFor);
    bool InInto = llvm::any_of(Into.Arguments, IsFor);
    if (!InInto) {
      // Only From knows something: merging with nothing known.
      CallArgument Known = *It;
      mergeArgument(Known, nullptr);
      A = Known;
      continue;
    }
    mergeArgument(A, It == From.Arguments.end() ? nullptr : &*It);
  }
  Into.Arguments.clear();
  for (auto &[Param, A] : Args)
    if (!knowsNothing(A))
      Into.Arguments.push_back(std::move(A));
}
} // namespace

void ssaf::mergeSummaries(UnsafetyScoreEntitySummary &Into,
                          const UnsafetyScoreEntitySummary &From) {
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

  if (Into.Definition)
    Into.Definition->File = Files.IntoMap[Into.Definition->File];
  if (From.Definition) {
    FunctionDefinition D = *From.Definition;
    D.File = Files.FromMap[D.File];
    if (!Into.Definition) {
      Into.Definition = D;
    } else {
      FunctionDefinition &I = *Into.Definition;
      if (std::tie(D.File, D.Line, D.Column, D.Expansion) <
          std::tie(I.File, I.Line, I.Column, I.Expansion)) {
        I.File = D.File;
        I.Line = D.Line;
        I.Column = D.Column;
        I.Expansion = D.Expansion;
      }
      I.Vis = std::max(I.Vis, D.Vis);
      I.Virtual |= D.Virtual;
    }
  }

  // The copies of one entity have the same name; keep the smaller (and the
  // first file) if they do not, so the result does not depend on the order.
  if (Into.NameFile)
    Into.NameFile = Files.IntoMap[*Into.NameFile];
  std::optional<unsigned> FromNameFile;
  if (From.NameFile)
    FromNameFile = Files.FromMap[*From.NameFile];
  if (Into.ReadableName.empty() ||
      (!From.ReadableName.empty() && From.ReadableName < Into.ReadableName))
    Into.ReadableName = From.ReadableName;
  if (!Into.NameFile || (FromNameFile && *FromNameFile < *Into.NameFile))
    Into.NameFile = FromNameFile;
  Into.Internal |= From.Internal;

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
}
