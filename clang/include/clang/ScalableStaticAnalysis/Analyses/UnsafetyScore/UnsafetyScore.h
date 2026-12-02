//===- UnsafetyScore.h ------------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The UnsafetyScore summary records, for every contributor (function, global
// variable or record), the operations whose behavior may be undefined. Each
// such operation creates one obligation per way it may go wrong: `*p` may
// dereference a null pointer and may dereference a dangling one, so it creates
// a Null and a Lifetime obligation. The score of a project is the number of
// obligations that nothing proves to hold.
//
// Obligations are keyed by the file location of the operation, so the same
// operation seen in several translation units (e.g. an inline function in a
// header) can be counted once after linking.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORE_H
#define LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORE_H

#include "clang/ScalableStaticAnalysis/Core/Model/SummaryName.h"
#include "clang/ScalableStaticAnalysis/Core/TUSummary/EntitySummary.h"
#include "llvm/ADT/StringRef.h"
#include <cstdint>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

namespace clang::ssaf {

/// A way an operation may have undefined behavior.
enum class ObligationCategory : uint8_t {
  /// Dereferencing a pointer that may be null.
  Null,
  /// Dereferencing a pointer that may dangle.
  Lifetime,
  /// Pointer arithmetic or indexing that may leave the bounds of an object.
  Bounds,
  /// Signed integer arithmetic that may overflow.
  Overflow,
  /// Integer division or remainder by a value that may be zero.
  DivByZero,
  /// A shift whose amount may be negative or not less than the bit width.
  Shift,
  /// A cast the type system does not check.
  Cast,
  /// A floating-point to integer conversion whose value may not fit.
  Conversion,
};

/// What is known about whether an obligation holds. Unlike the mechanism, it
/// tells apart outcomes that matter for the score, e.g. an obligation that
/// is discharged from one whose violation is made to trap, which the
/// toolchain oracles will add.
enum class Verdict : uint8_t {
  /// Nothing shows that the obligation holds.
  Unsafe,
  /// The obligation is shown to hold, by Obligation::By.
  Discharged,
};

/// What discharged an obligation.
enum class Mechanism : uint8_t {
  None,
  /// The pointer is non-null on every path reaching the dereference.
  KnownNonNull,
  /// The index is a constant within the bounds of the array.
  ConstantIndex,
};

/// \returns the stable name of \p C used in serialized summaries.
llvm::StringRef toString(ObligationCategory C);
llvm::StringRef toString(Verdict V);
llvm::StringRef toString(Mechanism M);

/// \returns the enumerator named \p Name, or std::nullopt if there is none.
std::optional<ObligationCategory> categoryFromString(llvm::StringRef Name);
std::optional<Verdict> verdictFromString(llvm::StringRef Name);
std::optional<Mechanism> mechanismFromString(llvm::StringRef Name);

/// One obligation: a category at the location of an operation.
struct Obligation {
  ObligationCategory Category;
  /// Index into UnsafetyScoreEntitySummary::Files.
  unsigned File;
  unsigned Line;
  unsigned Column;
  /// Distinguishes obligations of the same category at the same location
  /// within one contributor, e.g. the two dereferences of `MACRO(p)` where
  /// `#define MACRO(x) (*x + *x)`. Assigned in traversal order, so it is
  /// stable across translation units that see the same code.
  unsigned Ordinal = 0;
  Verdict Result = Verdict::Unsafe;
  Mechanism By = Mechanism::None;

  bool operator==(const Obligation &Other) const {
    return std::tie(Category, File, Line, Column, Ordinal, Result, By) ==
           std::tie(Other.Category, Other.File, Other.Line, Other.Column,
                    Other.Ordinal, Other.Result, Other.By);
  }
};

struct UnsafetyScoreEntitySummary final : public EntitySummary {
  static constexpr llvm::StringLiteral Name = "UnsafetyScore";

  static SummaryName summaryName() { return SummaryName(Name.str()); }

  SummaryName getSummaryName() const override { return summaryName(); }

  /// The files obligations refer to, by real path when it is known.
  std::vector<std::string> Files;

  std::vector<Obligation> Obligations;

  bool empty() const { return Obligations.empty(); }

  bool operator==(const UnsafetyScoreEntitySummary &Other) const {
    return Files == Other.Files && Obligations == Other.Obligations;
  }
};

} // namespace clang::ssaf

#endif // LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORE_H
