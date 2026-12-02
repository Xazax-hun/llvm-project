//===- UnsafetyScore.cpp --------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Support/ErrorHandling.h"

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
    return Verdict::Discharged;
  case Mechanism::Sanitizer:
  case Mechanism::Trapv:
  case Mechanism::Hardening:
    return Verdict::Trapped;
  case Mechanism::SafeBuffersOptOut:
    return Verdict::Suppressed;
  }
  llvm_unreachable("unknown Mechanism");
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
  }
  llvm_unreachable("unknown Mechanism");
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
      .Default(std::nullopt);
}
