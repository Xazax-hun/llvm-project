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
    EntityId G = getIdTable(Suite).getId(EntityName("c:@F@g", "", {}));
    for (ChargedObligation &C : R.Charges)
      if (C.Origin != ChargeOrigin::Body)
        C.Callee = F;
    // Virtual calls charged one method are charged g.
    for (ChargedObligation &C : R.Charges)
      if (C.Override)
        C.Override = G;
    // Annotations are of g.
    for (AnnotationRecord &A : R.Annotations)
      A.Function = G;
    // Sets of owners: {f} < {f, g} < {g}, as the ids are assigned in order.
    if (R.Owners.empty())
      R.Owners = {{F}, {F, G}, {G}};
    if (R.Entities.empty())
      R.Entities = {{F, "f", 0, false},
                    {G, "ns::(anonymous namespace)::g", 1, true}};
    // Charges trusting a declaration trust g, holding a pointer declared at
    // b.h:6:3.
    for (ChargedObligation &C : R.Charges)
      if (C.Trusts) {
        C.Trusts = G;
        R.Entities[1].TrustedAt = DeclarationLocation{1, 6, 3, 0};
        R.Entities[1].TrustedHolder = true;
      }
    // Sources: sorted by location, a count above 2^53 written as a string.
    if (R.Sources.empty())
      R.Sources = {{{{0, 2, 3, 0, 0}, ExportCounts::LifetimeArgument, F, 2},
                    {{1, 7, 1, 0x1234, 1},
                     ExportCounts::CastOpaque,
                     G,
                     (uint64_t(1) << 60) + 1}}};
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
    Small[ExportCounts::CastArgument] = 1;
    Small[ExportCounts::UnionOpaque] = 3;
    Small[ExportCounts::BoundsContract] = 2;
    Small[ExportCounts::EscapeArgument] = 4;
    Small[ExportCounts::EscapeOpaque] = 5;
    Small[ExportCounts::EscapeInto] = 6;
    // Above 2^53: written as a string.
    Huge[ExportCounts::LifetimeOpaque] = (uint64_t(1) << 60) + 1;
    R.Counts = {Small, Huge};
    std::sort(R.Counts.begin(), R.Counts.end());

    ChargedObligation Body;
    Body.At = {0, 3, 5, 0xabcdef0123456789, 1};
    Body.Category = ObligationCategory::Null;
    Body.Conditional = {{Mechanism::WebKitRefCounted, true}};
    Body.Owners = 1;
    ChargedObligation Call;
    Call.Origin = ChargeOrigin::Call;
    Call.At = {1, 4, 1, 0, 0};
    Call.Param = 0;
    Call.Counts = 1;
    Call.Conditional = {{Mechanism::WebKitChecked, false}};
    Call.EscapeBy = Mechanism::StaticStorage;
    Call.IntoBy = Mechanism::OwnStorage;
    Call.Forwards = 2;
    Call.Owners = 2;
    Call.Own = 0;
    Call.Through = 1;
    Call.Sources = 0;
    ChargedObligation Truncated = Call;
    Truncated.At.Line = 5;
    Truncated.Through = std::nullopt;
    Truncated.ThroughTruncated = true;
    ChargedObligation Fallback;
    Fallback.Origin = ChargeOrigin::ApiFallback;
    Fallback.At = {0, 1, 5, 0, 0};
    ChargedObligation Indirect;
    Indirect.Origin = ChargeOrigin::IndirectCall;
    Indirect.At = {0, 9, 2, 0, 0};
    Indirect.Owners = 0;
    R.Charges = {Body, Call, Truncated, Fallback, Indirect};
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
  ASSERT_EQ(Got->Owners.size(), 3u);
  ASSERT_EQ(Got->Entities.size(), 2u);
  EXPECT_EQ(Got->Entities[1].Name, "ns::(anonymous namespace)::g");
  EXPECT_EQ(Got->Entities[1].File, 1u);
  EXPECT_TRUE(Got->Entities[1].Internal);
  EXPECT_EQ(Got->Owners[1].size(), 2u);
  ASSERT_EQ(Got->Sources.size(), 1u);
  ASSERT_EQ(Got->Sources[0].size(), 2u);
  EXPECT_EQ(Got->Sources[0][0].At, (ChargeLocation{0, 2, 3, 0, 0}));
  EXPECT_EQ(Got->Sources[0][0].Slot, ExportCounts::LifetimeArgument);
  EXPECT_EQ(Got->Sources[0][0].Count, 2u);
  EXPECT_EQ(Got->Sources[0][1].At, (ChargeLocation{1, 7, 1, 0x1234, 1}));
  EXPECT_EQ(Got->Sources[0][1].Slot, ExportCounts::CastOpaque);
  EXPECT_EQ(Got->Sources[0][1].Count, (uint64_t(1) << 60) + 1);
  EXPECT_EQ(Got->Sources[0][0].Function, Got->Entities[0].Id);
  EXPECT_EQ(Got->Sources[0][1].Function, Got->Entities[1].Id);
  ASSERT_EQ(Got->Charges.size(), R.Charges.size());
  for (size_t I = 0; I < R.Charges.size(); ++I) {
    // roundTrip gives every charge but those of the body a callee.
    EXPECT_EQ(Got->Charges[I].Origin, R.Charges[I].Origin);
    EXPECT_EQ(Got->Charges[I].At, R.Charges[I].At);
    EXPECT_EQ(Got->Charges[I].Category, R.Charges[I].Category);
    EXPECT_EQ(Got->Charges[I].Param, R.Charges[I].Param);
    EXPECT_EQ(Got->Charges[I].Callee.has_value(),
              R.Charges[I].Origin != ChargeOrigin::Body);
    EXPECT_EQ(Got->Charges[I].Counts, R.Charges[I].Counts);
    EXPECT_EQ(Got->Charges[I].Conditional, R.Charges[I].Conditional);
    EXPECT_EQ(Got->Charges[I].Forwards, R.Charges[I].Forwards);
    EXPECT_EQ(Got->Charges[I].EscapeBy, R.Charges[I].EscapeBy);
    EXPECT_EQ(Got->Charges[I].IntoBy, R.Charges[I].IntoBy);
    EXPECT_EQ(Got->Charges[I].Owners, R.Charges[I].Owners);
    EXPECT_EQ(Got->Charges[I].Own, R.Charges[I].Own);
    EXPECT_EQ(Got->Charges[I].Through, R.Charges[I].Through);
    EXPECT_EQ(Got->Charges[I].ThroughTruncated, R.Charges[I].ThroughTruncated);
    EXPECT_EQ(Got->Charges[I].Sources, R.Charges[I].Sources);
    EXPECT_EQ(Got->Charges[I].Callee.has_value(),
              R.Charges[I].Origin != ChargeOrigin::Body);
  }
}

TEST_F(UnsafetyScoreFormatTest, RoundTripsAnnotations) {
  UnsafetyScoreResult R = sample();
  CheckedAnnotation Checked, Fired;
  Checked.At = {1, 2, 12, 0};
  Fired.Param = 1;
  Fired.At = {1, 2, 20, 0x42};
  Fired.Check = AnnotationCheck::Fired;
  // roundTrip gives them their function.
  EntityIdTable Placeholders;
  EntityId Placeholder = Placeholders.getId(EntityName("c:@F@x", "", {}));
  R.Annotations = {{Placeholder, Checked}, {Placeholder, Fired}};
  auto Round = roundTrip(R);
  ASSERT_THAT_EXPECTED(Round, llvm::Succeeded());
  auto Got = Round->get<UnsafetyScoreResult>();
  ASSERT_THAT_EXPECTED(Got, llvm::Succeeded());
  ASSERT_EQ(Got->Annotations.size(), 2u);
  EXPECT_EQ(Got->Annotations[0].Function, Got->Entities[1].Id);
  EXPECT_EQ(Got->Annotations[0].Annotation, Checked);
  EXPECT_EQ(Got->Annotations[1].Annotation, Fired);

  // Sorted by function and key.
  std::swap(R.Annotations[0], R.Annotations[1]);
  EXPECT_THAT_EXPECTED(roundTrip(R), llvm::Failed());
}

TEST_F(UnsafetyScoreFormatTest, RoundTripsTrustedDeclarations) {
  UnsafetyScoreResult R = sample();
  ChargedObligation Trusting;
  Trusting.At = {0, 8, 1, 0, 0};
  Trusting.Category = ObligationCategory::Escape;
  Trusting.By = Mechanism::UncheckedAnnotation;
  Trusting.Owners = 0;
  // roundTrip makes it trust g, holding a pointer declared at b.h:6:3.
  EntityIdTable Placeholders;
  Trusting.Trusts = Placeholders.getId(EntityName("c:@F@x", "", {}));
  R.Charges.insert(R.Charges.begin() + 1, Trusting);
  auto Round = roundTrip(R);
  ASSERT_THAT_EXPECTED(Round, llvm::Succeeded());
  auto Got = Round->get<UnsafetyScoreResult>();
  ASSERT_THAT_EXPECTED(Got, llvm::Succeeded());
  EXPECT_EQ(Got->Charges[1].By, Mechanism::UncheckedAnnotation);
  EXPECT_EQ(Got->Charges[1].Trusts, Got->Entities[1].Id);
  EXPECT_EQ(Got->Entities[1].TrustedAt, (DeclarationLocation{1, 6, 3, 0}));
  EXPECT_TRUE(Got->Entities[1].TrustedHolder);
  EXPECT_FALSE(Got->Entities[1].OwnerInvariant);
}

TEST_F(UnsafetyScoreFormatTest, RoundTripsLifetimeBound) {
  UnsafetyScoreResult R = sample();
  ChargedObligation Trusting;
  Trusting.At = {0, 8, 1, 0, 0};
  Trusting.Category = ObligationCategory::Lifetime;
  Trusting.By = Mechanism::LifetimeBound;
  Trusting.Owners = 0;
  EntityIdTable Placeholders;
  EntityId Placeholder = Placeholders.getId(EntityName("c:@F@x", "", {}));
  Trusting.Trusts = Placeholder;
  R.Charges.insert(R.Charges.begin() + 1, Trusting);
  CheckedAnnotation OnThis;
  OnThis.Kind = AnnotationKind::LifetimeBound;
  OnThis.Param = ImplicitObjectParam;
  OnThis.At = {1, 2, 12, 0};
  R.Annotations = {{Placeholder, OnThis}};
  auto Round = roundTrip(R);
  ASSERT_THAT_EXPECTED(Round, llvm::Succeeded());
  auto Got = Round->get<UnsafetyScoreResult>();
  ASSERT_THAT_EXPECTED(Got, llvm::Succeeded());
  EXPECT_EQ(Got->Charges[1].By, Mechanism::LifetimeBound);
  EXPECT_EQ(Got->Charges[1].Trusts, Got->Entities[1].Id);
  ASSERT_EQ(Got->Annotations.size(), 1u);
  EXPECT_EQ(Got->Annotations[0].Annotation, OnThis);

  // Only a Lifetime obligation trusts `lifetimebound`.
  R.Charges[1].Category = ObligationCategory::Null;
  EXPECT_THAT_EXPECTED(roundTrip(R), llvm::Failed());
}

TEST_F(UnsafetyScoreFormatTest, RoundTripsOverrides) {
  UnsafetyScoreResult R = sample();
  // roundTrip makes the call charged g.
  EntityIdTable Placeholders;
  R.Charges[1].Override = Placeholders.getId(EntityName("c:@F@x", "", {}));
  auto Round = roundTrip(R);
  ASSERT_THAT_EXPECTED(Round, llvm::Succeeded());
  auto Got = Round->get<UnsafetyScoreResult>();
  ASSERT_THAT_EXPECTED(Got, llvm::Succeeded());
  EXPECT_EQ(Got->Charges[1].Override, Got->Entities[1].Id);
  EXPECT_FALSE(Got->Charges[2].Override);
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

TEST_F(UnsafetyScoreFormatTest, RejectsOwnersOutOfRange) {
  UnsafetyScoreResult R = sample();
  R.Charges[0].Owners = 3;
  auto Round = roundTrip(R);
  EXPECT_THAT_EXPECTED(Round, llvm::Failed());
}

TEST_F(UnsafetyScoreFormatTest, RejectsSourcesOutOfRange) {
  UnsafetyScoreResult R = sample();
  R.Charges[1].Sources = 1;
  auto Round = roundTrip(R);
  EXPECT_THAT_EXPECTED(Round, llvm::Failed());
}

TEST_F(UnsafetyScoreFormatTest, RejectsSourcesOfUnnamedFunctions) {
  // The second source is g's: without g in "entities", it is rejected.
  ASSERT_THAT_EXPECTED(roundTrip(sample()), llvm::Succeeded());
  auto JSON = readJSONFromFile("wpa.json");
  ASSERT_THAT_EXPECTED(JSON, llvm::Succeeded());
  std::string Text;
  llvm::raw_string_ostream(Text) << *JSON;
  llvm::StringRef G = ",{\"file\":1,\"id\":";
  size_t Begin = Text.find(G);
  ASSERT_NE(Begin, std::string::npos) << Text;
  llvm::StringRef End = "(anonymous namespace)::g\"}";
  size_t Stop = Text.find(End, Begin);
  ASSERT_NE(Stop, std::string::npos) << Text;
  Text.erase(Begin, Stop + End.size() - Begin);
  auto Bad = writeJSON(Text, "bad.json");
  ASSERT_THAT_EXPECTED(Bad, llvm::Succeeded());
  auto Read = JSONFormat().readWPASuite(*Bad);
  ASSERT_FALSE(Read);
  EXPECT_NE(llvm::toString(Read.takeError()).find("one of 'entities'"),
            std::string::npos);
}

TEST_F(UnsafetyScoreFormatTest, RejectsNonBooleanInternal) {
  ASSERT_THAT_EXPECTED(roundTrip(sample()), llvm::Succeeded());
  auto JSON = readJSONFromFile("wpa.json");
  ASSERT_THAT_EXPECTED(JSON, llvm::Succeeded());
  std::string Text;
  llvm::raw_string_ostream(Text) << *JSON;
  size_t At = Text.find("\"internal\":true");
  ASSERT_NE(At, std::string::npos) << Text;
  Text.replace(At, strlen("\"internal\":true"), "\"internal\":\"yes\"");
  auto Bad = writeJSON(Text, "bad.json");
  ASSERT_THAT_EXPECTED(Bad, llvm::Succeeded());
  EXPECT_THAT_EXPECTED(JSONFormat().readWPASuite(*Bad), llvm::Failed());
}

} // namespace
