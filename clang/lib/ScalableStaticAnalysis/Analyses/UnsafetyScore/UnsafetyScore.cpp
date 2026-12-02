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
  }
  llvm_unreachable("unknown ObligationCategory");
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
