//===- UnsafetyScoreFormatTest.cpp ----------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Round trips of UnsafetyScoreResult through the JSON format.
//
//===----------------------------------------------------------------------===//

#include "JSONFormatTest.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScoreAnalysis.h"
#include "clang/ScalableStaticAnalysis/Core/Model/EntityIdTable.h"
#include "clang/ScalableStaticAnalysis/Core/Model/EntityName.h"
#include "clang/ScalableStaticAnalysis/Core/Serialization/JSONFormat.h"
#include "clang/ScalableStaticAnalysis/Core/WholeProgramAnalysis/WPASuite.h"
#include "llvm/Testing/Support/Error.h"
#include "gtest/gtest.h"
#include <memory>

using namespace clang;
using namespace ssaf;

namespace {

class UnsafetyScoreFormatTest : public JSONFormatTest {
protected:
  llvm::Expected<WPASuite> roundTrip(UnsafetyScoreResult R) {
    WPASuite Suite = makeWPASuite();
    EntityId F = getIdTable(Suite).getId(EntityName("c:@F@f", "", {}));
    for (ChargedObligation &C : R.Charges)
      if (C.Origin != ChargeOrigin::Body)
        C.Callee = F;
    getData(Suite).emplace(UnsafetyScoreResult::analysisName(),
                           std::make_unique<UnsafetyScoreResult>(std::move(R)));
    PathString Path = makePath("wpa.json");
    if (auto Err = JSONFormat().writeWPASuite(Suite, Path))
      return std::move(Err);
    return JSONFormat().readWPASuite(Path);
  }

  static UnsafetyScoreResult sample() {
    UnsafetyScoreResult R;
    R.Files = {"/a.cpp", "/b.h"};
    ExportCounts Small, Huge;
    Small[ExportCounts::NullArgument] = 1;
    Small[ExportCounts::BoundsContract] = 2;
    // Above 2^53: written as a string.
    Huge[ExportCounts::LifetimeOpaque] = (uint64_t(1) << 60) + 1;
    R.Counts = {Small, Huge};
    std::sort(R.Counts.begin(), R.Counts.end());

    ChargedObligation Body;
    Body.At = {0, 3, 5, 0xabcdef0123456789, 1};
    Body.Category = ObligationCategory::Null;
    Body.Conditional = {{Mechanism::WebKitRefCounted, true}};
    ChargedObligation Call;
    Call.Origin = ChargeOrigin::Call;
    Call.At = {1, 4, 1, 0, 0};
    Call.Param = 0;
    Call.Counts = 1;
    Call.NullBy = Mechanism::KnownNonNull;
    Call.Conditional = {{Mechanism::WebKitChecked, false}};
    Call.Forwards = 2;
    ChargedObligation Fallback;
    Fallback.Origin = ChargeOrigin::ApiFallback;
    Fallback.At = {0, 1, 5, 0, 0};
    ChargedObligation Indirect;
    Indirect.Origin = ChargeOrigin::IndirectCall;
    Indirect.At = {0, 9, 2, 0, 0};
    Indirect.Unprotected = 3;
    R.Charges = {Body, Call, Fallback, Indirect};
    return R;
  }
};

TEST_F(UnsafetyScoreFormatTest, RoundTrips) {
  UnsafetyScoreResult R = sample();
  auto Round = roundTrip(R);
  ASSERT_THAT_EXPECTED(Round, llvm::Succeeded());
  auto Got = Round->get<UnsafetyScoreResult>();
  ASSERT_THAT_EXPECTED(Got, llvm::Succeeded());
  EXPECT_EQ(Got->Files, R.Files);
  EXPECT_EQ(Got->Counts, R.Counts);
  ASSERT_EQ(Got->Charges.size(), R.Charges.size());
  for (size_t I = 0; I < R.Charges.size(); ++I) {
    EXPECT_EQ(Got->Charges[I].key(), R.Charges[I].key());
    EXPECT_EQ(Got->Charges[I].Counts, R.Charges[I].Counts);
    EXPECT_EQ(Got->Charges[I].Conditional, R.Charges[I].Conditional);
    EXPECT_EQ(Got->Charges[I].Forwards, R.Charges[I].Forwards);
    EXPECT_EQ(Got->Charges[I].Unprotected, R.Charges[I].Unprotected);
    EXPECT_EQ(Got->Charges[I].Callee.has_value(),
              R.Charges[I].Origin != ChargeOrigin::Body);
  }
}

TEST_F(UnsafetyScoreFormatTest, RejectsUnsortedCharges) {
  UnsafetyScoreResult R = sample();
  std::swap(R.Charges[0], R.Charges[1]);
  auto Round = roundTrip(R);
  EXPECT_THAT_EXPECTED(Round, llvm::Failed());
}

TEST_F(UnsafetyScoreFormatTest, RejectsRowsOutOfRange) {
  UnsafetyScoreResult R = sample();
  R.Charges[1].Counts = 7;
  auto Round = roundTrip(R);
  EXPECT_THAT_EXPECTED(Round, llvm::Failed());
}

} // namespace
