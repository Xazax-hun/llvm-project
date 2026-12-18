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
#include "llvm/Support/FileSystem.h"
#include "llvm/Testing/Support/Error.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include <memory>
#include <set>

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
    // Annotations are of g.
    for (AnnotationRecord &A : R.Annotations)
      A.Function = G;
    // Sets of owners: {f} < {f, g} < {g}, as the ids are assigned in order.
    if (R.Owners.empty())
      R.Owners = {{F}, {F, G}, {G}};
    if (R.Entities.empty())
      R.Entities = {{F, 0, false}, {G, 1, true}};
    // Charges trusting a declaration trust g, holding a pointer declared at
    // b.h:6:3.
    for (ChargedObligation &C : R.Charges)
      if (C.Trusts) {
        C.Trusts = G;
        R.Entities[1].TrustedAt = DeclarationLocation{1, 6, 3, 0};
        R.Entities[1].TrustedHolder = true;
      }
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
    ExportCounts Small, Other;
    Small[ExportCounts::Cast] = 1;
    Small[ExportCounts::Union] = 3;
    Small[ExportCounts::Bounds] = 2;
    Small[ExportCounts::EscapeArgument] = 4;
    Small[ExportCounts::EscapeOpaque] = 5;
    Small[ExportCounts::EscapeInto] = 6;
    Other[ExportCounts::LifetimeOpaque] = 1;
    R.Counts = {Small, Other};
    std::sort(R.Counts.begin(), R.Counts.end());

    ChargedObligation Body;
    Body.At = {0, 3, 5, 0xabcdef0123456789, 1};
    Body.Category = ObligationCategory::Null;
    // Read back in the order of the mechanisms, not of their names.
    Body.Conditional = {{Mechanism::WebKitRefCounted},
                        {Mechanism::WebKitChecked}};
    Body.Owners = 1;
    ChargedObligation Lifetime;
    Lifetime.At = {0, 8, 5, 0, 0};
    Lifetime.Category = ObligationCategory::Lifetime;
    Lifetime.Owners = 1;
    ChargedObligation Call;
    Call.Origin = ChargeOrigin::Call;
    Call.At = {1, 4, 1, 0, 0};
    Call.Param = 0;
    Call.Counts = 1;
    Call.Conditional = {{Mechanism::WebKitChecked}};
    Call.EscapeBy = Mechanism::StaticStorage;
    Call.IntoBy = Mechanism::OwnStorage;
    Call.OpaqueBy = Mechanism::StaticStorage;
    Call.Forwards = 2;
    Call.Owners = 2;
    Call.Roots[1] = 1;
    ChargedObligation Second = Call;
    Second.At.Line = 5;
    ChargedObligation Fallback;
    Fallback.Origin = ChargeOrigin::ApiFallback;
    Fallback.At = {0, 1, 5, 0, 0};
    Fallback.Owners = 0;
    ChargedObligation Indirect;
    Indirect.Origin = ChargeOrigin::IndirectCall;
    Indirect.At = {0, 9, 2, 0, 0};
    Indirect.Owners = 0;
    R.Charges = {Body, Lifetime, Call, Second, Fallback, Indirect};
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
  EXPECT_EQ(Got->Entities[1].File, 1u);
  EXPECT_TRUE(Got->Entities[1].Internal);
  EXPECT_EQ(Got->Owners[1].size(), 2u);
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
    EXPECT_EQ(Got->Charges[I].Roots, R.Charges[I].Roots);
    EXPECT_EQ(Got->Charges[I].Callee.has_value(),
              R.Charges[I].Origin != ChargeOrigin::Body);
  }
  // A set of roots must be one of the sets of owners.
  R.Charges[2].Roots[0] = 3;
  EXPECT_THAT_EXPECTED(roundTrip(R), llvm::Failed());
}

TEST_F(UnsafetyScoreFormatTest, RoundTripsAnnotations) {
  UnsafetyScoreResult R = sample();
  CheckedAnnotation Checked{AnnotationKind::NoEscape, 0};
  CheckedAnnotation Fired{AnnotationKind::NoEscape, 1, false, "fired"};
  CheckedAnnotation Bound{AnnotationKind::LifetimeBound, ImplicitObjectParam};
  // roundTrip gives them their function.
  EntityIdTable Placeholders;
  EntityId Placeholder = Placeholders.getId(EntityName("c:@F@x", "", {}));
  DeclarationLocation At{1, 2, 12, 0x42};
  R.Annotations = {{Placeholder, At, Checked},
                   {Placeholder, At, Fired},
                   {Placeholder, At, Bound}};
  auto Round = roundTrip(R);
  ASSERT_THAT_EXPECTED(Round, llvm::Succeeded());
  auto Got = Round->get<UnsafetyScoreResult>();
  ASSERT_THAT_EXPECTED(Got, llvm::Succeeded());
  ASSERT_EQ(Got->Annotations.size(), 3u);
  EXPECT_EQ(Got->Annotations[0].Function, Got->Entities[1].Id);
  EXPECT_EQ(Got->Annotations[0].At, At);
  EXPECT_EQ(Got->Annotations[0].Annotation, Checked);
  EXPECT_EQ(Got->Annotations[1].Annotation, Fired);
  EXPECT_EQ(Got->Annotations[2].Annotation, Bound);
}

TEST_F(UnsafetyScoreFormatTest, RoundTripsTrustedDeclarations) {
  UnsafetyScoreResult R = sample();
  ChargedObligation Trusting;
  Trusting.At = {0, 8, 1, 0, 0};
  Trusting.Category = ObligationCategory::Null;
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

TEST_F(UnsafetyScoreFormatTest, RoundTripsDefinedFunctions) {
  UnsafetyScoreResult R = sample();
  auto Old = roundTrip(R);
  ASSERT_THAT_EXPECTED(Old, llvm::Succeeded());
  auto GotOld = Old->get<UnsafetyScoreResult>();
  ASSERT_THAT_EXPECTED(GotOld, llvm::Succeeded());
  EXPECT_FALSE(GotOld->Entities[0].Defined);

  // roundTrip names f and g as it did.
  R.Entities = GotOld->Entities;
  R.Entities[0].Defined = true;
  ASSERT_FALSE(llvm::sys::fs::remove(makePath("wpa.json")));
  auto Round = roundTrip(R);
  ASSERT_THAT_EXPECTED(Round, llvm::Succeeded());
  auto Got = Round->get<UnsafetyScoreResult>();
  ASSERT_THAT_EXPECTED(Got, llvm::Succeeded());
  EXPECT_TRUE(Got->Entities[0].Defined);
  EXPECT_FALSE(Got->Entities[1].Defined);
}

TEST_F(UnsafetyScoreFormatTest, RejectsRowsOutOfRange) {
  UnsafetyScoreResult R = sample();
  R.Charges[2].Counts = 7;
  auto Round = roundTrip(R);
  EXPECT_THAT_EXPECTED(Round, llvm::Failed());
}

TEST_F(UnsafetyScoreFormatTest, RejectsOwnersOutOfRange) {
  UnsafetyScoreResult R = sample();
  R.Charges[0].Owners = 3;
  auto Round = roundTrip(R);
  EXPECT_THAT_EXPECTED(Round, llvm::Failed());
}

TEST_F(UnsafetyScoreFormatTest, RejectsEmptyOwners) {
  // Reports take the first owner of a charge.
  UnsafetyScoreResult R = sample();
  R.Owners = {{}, {}, {}};
  auto Round = roundTrip(R);
  ASSERT_FALSE(Round);
  EXPECT_THAT(llvm::toString(Round.takeError()),
              testing::HasSubstr("expected a non-empty set of owners"));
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

TEST_F(UnsafetyScoreFormatTest, RejectsDuplicateEntities) {
  // Reports look an entity up by id: two with the same id would make the
  // one found depend on the sort.
  UnsafetyScoreResult R = sample();
  ASSERT_THAT_EXPECTED(roundTrip(R), llvm::Succeeded());
  auto JSON = readJSONFromFile("wpa.json");
  ASSERT_THAT_EXPECTED(JSON, llvm::Succeeded());
  llvm::json::Object *Result = JSON->getAsObject()
                                   ->getArray("results")
                                   ->front()
                                   .getAsObject()
                                   ->getObject("result");
  ASSERT_TRUE(Result);
  llvm::json::Array *Entities = Result->getArray("entities");
  ASSERT_TRUE(Entities && !Entities->empty());
  Entities->push_back(llvm::json::Value(Entities->front()));
  std::string Text;
  llvm::raw_string_ostream(Text) << *JSON;
  auto Bad = writeJSON(Text, "bad.json");
  ASSERT_THAT_EXPECTED(Bad, llvm::Succeeded());
  auto Read = JSONFormat().readWPASuite(*Bad);
  ASSERT_FALSE(Read);
  EXPECT_THAT(llvm::toString(Read.takeError()),
              testing::HasSubstr("unique ids"));
}

/// The result of the only analysis in \p File, a WPASuite file, as JSON.
static const llvm::json::Object *resultOf(const llvm::json::Value &File) {
  const llvm::json::Array *Results = File.getAsObject()->getArray("results");
  if (!Results || Results->size() != 1)
    return nullptr;
  return (*Results)[0].getAsObject()->getObject("result");
}

/// Calls \p F with every entity id in \p V.
static void forEachEntityId(const llvm::json::Value &V,
                            llvm::function_ref<void(uint64_t)> F) {
  if (const llvm::json::Object *O = V.getAsObject()) {
    if (O->size() == 1 && O->get("@")) {
      F(*O->getInteger("@"));
      return;
    }
    for (const auto &[Key, Member] : *O)
      forEachEntityId(Member, F);
  } else if (const llvm::json::Array *A = V.getAsArray()) {
    for (const llvm::json::Value &E : *A)
      forEachEntityId(E, F);
  }
}

// A result is written by the write hook and read by the read hook of its
// codec, a piece at a time, or, for a result held as one JSON value, whole.
TEST_F(UnsafetyScoreFormatTest, StreamingAgreesWithTheCodec) {
  UnsafetyScoreResult R = sample();
  CheckedAnnotation Checked{AnnotationKind::NoEscape, 0};
  EntityIdTable Placeholders;
  EntityId Placeholder = Placeholders.getId(EntityName("c:@F@x", "", {}));
  R.Annotations = {{Placeholder, DeclarationLocation{1, 2, 12, 0}, Checked}};
  SystemRootSet Roots;
  Roots.Roots.push_back(SystemRoot{"/usr/include"});
  Roots.TranslationUnits = 3;
  R.SystemRoots = {Roots};
  R.SignedOverflowDefined = 2;
  R.RelaxedAliasing = 1;
  R.ExtractionConfigs = {{"0123456789abcdef", 2}};
  // Written by the write hook, read by the read hook.
  auto Streamed = roundTrip(R);
  ASSERT_THAT_EXPECTED(Streamed, llvm::Succeeded());
  auto File = readJSONFromFile("wpa.json");
  ASSERT_THAT_EXPECTED(File, llvm::Succeeded());
  const llvm::json::Object *Written = resultOf(*File);
  ASSERT_NE(Written, nullptr);

  auto Codec = JSONFormat::AnalysisResultRegistry::instantiate(
      UnsafetyScoreResult::analysisName());
  ASSERT_THAT_EXPECTED(Codec, llvm::Succeeded());
  const JSONFormat::AnalysisResultStreamHooks &Hooks = (*Codec)->hooks();
  ASSERT_NE(Hooks.Write, nullptr);
  ASSERT_NE(Hooks.Read, nullptr);
  auto ToJSON = [](EntityId Id) {
    return llvm::json::Object{{"@", uint64_t(getIndex(Id))}};
  };
  auto FromJSON = [](const llvm::json::Object &O) -> llvm::Expected<EntityId> {
    return makeEntityId(*O.getInteger("@"));
  };

  // The read hook reads the result held whole.
  auto Parsed = Hooks.Read(*Written, JSONFormat::RawMembers(), FromJSON);
  ASSERT_THAT_EXPECTED(Parsed, llvm::Succeeded());

  // The write hook writes the same of both results, as they were written.
  auto Write = [&](const AnalysisResult &Result) {
    std::string Text;
    llvm::raw_string_ostream OS(Text);
    llvm::json::OStream J(OS);
    Hooks.Write(Result, J, ToJSON);
    return llvm::cantFail(llvm::json::parse(Text));
  };
  llvm::json::Value ByHook =
      Write(*getData(*Streamed).at(UnsafetyScoreResult::analysisName()));
  EXPECT_EQ(ByHook, Write(**Parsed));
  EXPECT_EQ(ByHook, llvm::json::Value(llvm::json::Object(*Written)));
  // Everything written is there.
  for (llvm::StringRef Key :
       {"annotations", "charges", "counts", "entities", "extraction_configs",
        "files", "owners", "system_roots"})
    EXPECT_TRUE(Written->get(Key)) << Key.str();
  const auto &Read = static_cast<const UnsafetyScoreResult &>(**Parsed);
  EXPECT_EQ(Read.ExtractionConfigs, R.ExtractionConfigs);
  // In the order printing the value gives the keys.
  auto Text = llvm::MemoryBuffer::getFile(makePath("wpa.json"));
  ASSERT_TRUE(Text);
  llvm::StringRef T = (*Text)->getBuffer();
  EXPECT_LT(T.find("\"entities\""), T.find("\"extraction_configs\""));
  EXPECT_LT(T.find("\"extraction_configs\""), T.find("\"files\""));
}

// A WPASuite file has only the entities its results refer to in its id
// table, and all of them.
TEST_F(UnsafetyScoreFormatTest, IdTableHasTheReferencedEntities) {
  WPASuite Suite = makeWPASuite();
  EntityIdTable &Table = getIdTable(Suite);
  EntityId Unused = Table.getId(EntityName("c:@F@unused", "", {}));
  EntityId F = Table.getId(EntityName("c:@F@f", "", {}));
  Table.getId(EntityName("c:@F@unused2", "", {}));
  EntityId G = Table.getId(EntityName("c:@F@g", "", {}));
  UnsafetyScoreResult R = sample();
  for (ChargedObligation &C : R.Charges)
    if (C.Origin != ChargeOrigin::Body)
      C.Callee = F;
  R.Owners = {{F}, {F, G}, {G}};
  R.Entities = {{F, 0, false}, {G, 1, false}};
  getData(Suite).emplace(UnsafetyScoreResult::analysisName(),
                         std::make_unique<UnsafetyScoreResult>(std::move(R)));
  ASSERT_THAT_ERROR(JSONFormat().writeWPASuite(Suite, makePath("wpa.json")),
                    llvm::Succeeded());

  auto File = readJSONFromFile("wpa.json");
  ASSERT_THAT_EXPECTED(File, llvm::Succeeded());
  std::set<uint64_t> InTable;
  for (const llvm::json::Value &E : *File->getAsObject()->getArray("id_table"))
    InTable.insert(*E.getAsObject()->getInteger("id"));
  std::set<uint64_t> Written;
  forEachEntityId(*File->getAsObject()->get("results"),
                  [&](uint64_t Id) { Written.insert(Id); });
  EXPECT_EQ(Written, (std::set<uint64_t>{getIndex(F), getIndex(G)}));
  EXPECT_EQ(InTable, Written);
  EXPECT_FALSE(InTable.count(getIndex(Unused)));

  // And it reads back.
  auto Read = JSONFormat().readWPASuite(makePath("wpa.json"));
  ASSERT_THAT_EXPECTED(Read, llvm::Succeeded());
  EXPECT_EQ(getEntities(getIdTable(*Read)).size(), 2u);
}

} // namespace
