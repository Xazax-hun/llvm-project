//===- UnsafetyScoreReportTest.cpp ----------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScoreReport.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScoreHeatMap.h"
#include "clang/ScalableStaticAnalysis/Core/Model/EntityIdTable.h"
#include "clang/ScalableStaticAnalysis/Core/Model/EntityName.h"
#include "llvm/Testing/Support/Error.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include <map>
#include <string>

using namespace clang;
using namespace ssaf;
using ::testing::HasSubstr;

namespace {

//===----------------------------------------------------------------------===//
// Patterns
//===----------------------------------------------------------------------===//

bool matches(llvm::StringRef Pattern, llvm::StringRef S,
             ScorePattern::Kind K = ScorePattern::Kind::Name) {
  llvm::Expected<ScorePattern> P = ScorePattern::create(Pattern, K);
  if (!P) {
    ADD_FAILURE() << llvm::toString(P.takeError());
    return false;
  }
  return P->match(S);
}

TEST(ScorePatternTest, StarsStopAtSeparators) {
  EXPECT_TRUE(matches("WTF::*", "WTF::RefPtr"));
  EXPECT_FALSE(matches("WTF::*", "WTF::RefPtr::get"));
  EXPECT_TRUE(matches("WTF::**", "WTF::RefPtr::get"));
  EXPECT_TRUE(matches("WTF::*Ptr", "WTF::CheckedPtr"));
  EXPECT_FALSE(matches("WTF::*Ptr", "WTF::Ref::Ptr"));
  EXPECT_TRUE(matches("WTF::Ref?tr", "WTF::RefPtr"));
  // Nothing else is special.
  EXPECT_TRUE(matches("V::operator[]", "V::operator[]"));
  EXPECT_TRUE(matches("V::operator{}", "V::operator{}"));
  EXPECT_TRUE(matches("V::operator\\*", "V::operator*"));
  EXPECT_FALSE(matches("V::operator\\*", "V::operatorx"));
  auto Path = ScorePattern::Kind::Path;
  EXPECT_TRUE(matches("Source/WebCore/*", "Source/WebCore/a.cpp", Path));
  EXPECT_FALSE(matches("Source/WebCore/*", "Source/WebCore/dom/a.cpp", Path));
  EXPECT_TRUE(matches("Source/WebCore/**", "Source/WebCore/dom/a.cpp", Path));
  EXPECT_TRUE(matches("**/a.cpp", "Source/WebCore/dom/a.cpp", Path));
  EXPECT_TRUE(matches("*:*", "a:b", Path));
  llvm::Expected<ScorePattern> P =
      ScorePattern::create("Source/W*/x.cpp", Path);
  ASSERT_THAT_EXPECTED(P, llvm::Succeeded());
  EXPECT_EQ(P->literalPrefix(), "Source/W");
  EXPECT_FALSE(P->isLiteral());
  EXPECT_THAT_EXPECTED(ScorePattern::create("a\\", Path), llvm::Failed());
}

//===----------------------------------------------------------------------===//
// Configuration
//===----------------------------------------------------------------------===//

class UnsafetyScoreConfigTest : public ::testing::Test {
protected:
  llvm::Expected<UnsafetyScoreConfig>
  parse(llvm::StringRef Text,
        llvm::StringRef Path = "/project/Tools/trusted.yaml") {
    return UnsafetyScoreConfig::parse(
        Text, Path, [&](llvm::StringRef Path) -> llvm::Expected<std::string> {
          auto It = Files.find(Path.str());
          if (It == Files.end())
            return llvm::createStringError("no such file");
          return It->second;
        });
  }

  std::string error(llvm::StringRef Text) {
    llvm::Expected<UnsafetyScoreConfig> C = parse(Text);
    if (C)
      return "";
    return llvm::toString(C.takeError());
  }

  std::map<std::string, std::string> Files;
};

TEST_F(UnsafetyScoreConfigTest, AcceptsTheDeprecatedPerLevelWeight) {
  // Indirect calls no longer weigh the levels of their arguments, which are
  // charged as obligations; a configuration that still does parses, with a
  // warning.
  llvm::Expected<UnsafetyScoreConfig> C =
      parse("version: 1\nweights: { indirect_call: { base: 10, per_level: 500 "
            "} }\n");
  ASSERT_THAT_EXPECTED(C, llvm::Succeeded());
  EXPECT_EQ(C->Weight.IndirectBase, 10u);
  ASSERT_EQ(C->Warnings.size(), 1u);
  EXPECT_NE(C->Warnings[0].find("per_level' is deprecated and ignored"),
            std::string::npos);
}

TEST_F(UnsafetyScoreConfigTest, ParsesEverySection) {
  Files["/project/Source/WebCore/Expectations"] =
      "# Files with known violations\n"
      "dom/Legacy.cpp\n"
      "\n"
      "page/Old.cpp\n";
  llvm::Expected<UnsafetyScoreConfig> C = parse(R"(
version: 1
root: /project
weights:
  default: 2000
  categories: { bounds: 1500 }
  indirect_call: { base: 10 }
components:
  - { name: WebCore, paths: [ "Source/WebCore/**" ] }
  - { name: WebCore/dom, paths: [ "Source/WebCore/dom/**" ] }
  - { name: Generated, paths: [ "Source/**/Derived*" ] }
conditional:
  - family: webkit-ref-counted
    excluded_files: [ "Source/WebCore/page/Bad*.cpp" ]
    expectations:
      - { file: Source/WebCore/Expectations, prefix: Source/WebCore/ }
open_api:
  paths: [ "Source/WebKit/API/**" ]
  functions: [ "WebKit::WK*" ]
exclude: [ "Source/ThirdParty/**" ]
allowlist:
  - name: WTF::RefPtr
    discharges: [ null, lifetime, indirect-call ]
    justification: Checks for null and keeps the object alive.
    owner: security
  - name: "WebCore::(anonymous namespace)::clamp"
    file: Source/WebCore/Color.cpp
    discharges: [ overflow ]
    justification: Reviewed.
    owner: security
)");
  ASSERT_THAT_EXPECTED(C, llvm::Succeeded());
  EXPECT_EQ(C->Root, "/project");
  EXPECT_EQ(C->RootAsWritten, "/project");
  EXPECT_EQ(C->Weight.of(ObligationCategory::Null), 2000u);
  EXPECT_EQ(C->Weight.of(ObligationCategory::Bounds), 1500u);
  EXPECT_EQ(C->Weight.IndirectBase, 10u);
  // A category the configuration does not name has the default weight.
  EXPECT_EQ(C->Weight.of(ObligationCategory::Escape), 2000u);
  EXPECT_EQ(C->relativePath("/project/Source/WebCore/dom/Node.cpp"),
            "Source/WebCore/dom/Node.cpp");
  EXPECT_EQ(C->relativePath("/projectX/a.cpp"), "/projectX/a.cpp");
  EXPECT_EQ(C->relativePath("/elsewhere/x.cpp"), "/elsewhere/x.cpp");
  // The longest literal prefix wins.
  EXPECT_EQ(C->componentOf("Source/WebCore/dom/Node.cpp"), 1u);
  EXPECT_EQ(C->componentOf("Source/WebCore/page/Page.cpp"), 0u);
  EXPECT_EQ(C->componentOf("Source/WebCore/dom/DerivedSources.cpp"), 1u);
  EXPECT_EQ(C->componentOf("Source/WTF/wtf/Vector.h"), std::nullopt);
  // A tie: "Source/WebCore/" against "Source/" is no tie, but two patterns
  // with the same literal prefix are.
  std::optional<unsigned> Tie;
  EXPECT_EQ(C->componentOf("Source/WebCore/dom/Derived.cpp", &Tie), 1u);
  EXPECT_EQ(Tie, std::nullopt);
  EXPECT_TRUE(C->isExcluded("Source/ThirdParty/zlib/inflate.c"));
  EXPECT_FALSE(C->isExcluded("Source/WebCore/dom/Node.cpp"));
  EXPECT_TRUE(
      C->isInForce(Mechanism::WebKitRefCounted, "Source/WebCore/dom/Node.cpp"));
  EXPECT_FALSE(C->isInForce(Mechanism::WebKitRefCounted,
                            "Source/WebCore/dom/Legacy.cpp"));
  EXPECT_FALSE(C->isInForce(Mechanism::WebKitRefCounted,
                            "Source/WebCore/page/BadThing.cpp"));
  EXPECT_FALSE(
      C->isInForce(Mechanism::WebKitChecked, "Source/WebCore/dom/Node.cpp"));
  ASSERT_EQ(C->Conditional.size(), 1u);
  ASSERT_EQ(C->Conditional[0].Expectations.size(), 1u);
  EXPECT_EQ(C->Conditional[0].Expectations[0].second.size(), 2u);
  EXPECT_EQ(C->Conditional[0].Expectations[0].second[1].Line, 4u);
  ASSERT_EQ(C->Allowlist.size(), 2u);
  EXPECT_TRUE(C->Allowlist[0].IndirectCalls);
  EXPECT_TRUE(C->Allowlist[0].Categories[unsigned(ObligationCategory::Null)]);
  EXPECT_FALSE(
      C->Allowlist[0].Categories[unsigned(ObligationCategory::Bounds)]);
  EXPECT_EQ(C->Allowlist[1].key(),
            "WebCore::(anonymous namespace)::clamp @ Source/WebCore/Color.cpp");
  EXPECT_EQ(C->Fingerprint.size(), 64u);
  EXPECT_EQ(C->SectionFingerprints.size(), 7u);
}

TEST_F(UnsafetyScoreConfigTest, ComponentTies) {
  llvm::Expected<UnsafetyScoreConfig> C = parse(R"(
version: 1
components:
  - { name: A, paths: [ "src/*.cpp" ] }
  - { name: B, paths: [ "src/*" ] }
)");
  ASSERT_THAT_EXPECTED(C, llvm::Succeeded());
  std::optional<unsigned> Tie;
  EXPECT_EQ(C->componentOf("src/x.cpp", &Tie), 0u);
  EXPECT_EQ(Tie, 1u);
  EXPECT_EQ(C->componentOf("src/x.h", &Tie), 1u);
  EXPECT_EQ(Tie, std::nullopt);
}

TEST_F(UnsafetyScoreConfigTest, FingerprintsFollowTheContents) {
  llvm::Expected<UnsafetyScoreConfig> A =
      parse("version: 1\nexclude: [ \"a/*\" ]\n");
  llvm::Expected<UnsafetyScoreConfig> B =
      parse("version: 1\nexclude: [ \"b/*\" ]\n");
  ASSERT_THAT_EXPECTED(A, llvm::Succeeded());
  ASSERT_THAT_EXPECTED(B, llvm::Succeeded());
  EXPECT_NE(A->Fingerprint, B->Fingerprint);
  EXPECT_NE(A->SectionFingerprints["exclude"],
            B->SectionFingerprints["exclude"]);
  EXPECT_EQ(A->SectionFingerprints["allowlist"],
            B->SectionFingerprints["allowlist"]);
}

TEST_F(UnsafetyScoreConfigTest, FingerprintsDoNotDependOnTheCheckout) {
  // The same configuration, with a relative root and an expectations file,
  // in two checkouts.
  llvm::StringRef Text = R"(
version: 1
root: ../..
conditional:
  - family: webkit-checked
    expectations: [ { file: Expectations } ]
)";
  Files["/one/Expectations"] = "a.cpp\n";
  Files["/two/Expectations"] = "a.cpp\n";
  llvm::Expected<UnsafetyScoreConfig> One = parse(Text, "/one/Tools/X/c.yaml");
  llvm::Expected<UnsafetyScoreConfig> Two = parse(Text, "/two/Tools/X/c.yaml");
  ASSERT_THAT_EXPECTED(One, llvm::Succeeded());
  ASSERT_THAT_EXPECTED(Two, llvm::Succeeded());
  EXPECT_EQ(One->Root, "/one");
  EXPECT_EQ(Two->Root, "/two");
  EXPECT_EQ(One->Fingerprint, Two->Fingerprint);
  EXPECT_EQ(One->SectionFingerprints, Two->SectionFingerprints);
}

TEST_F(UnsafetyScoreConfigTest, RejectsInvalidConfigurations) {
  EXPECT_THAT(error("version: 2\n"), HasSubstr("unsupported version 2"));
  EXPECT_THAT(error("weights: {}\n"), HasSubstr("missing required key"));
  EXPECT_THAT(error("version: 1\nfoo: 1\n"), HasSubstr("unknown key 'foo'"));
  EXPECT_THAT(error("version: 1\nexclude: []\nexclude: []\n"),
              HasSubstr("duplicated mapping key 'exclude'"));
  EXPECT_THAT(error("version: 1\nweights: { categories: { nul: 1 } }\n"),
              HasSubstr("unknown obligation category 'nul'"));
  EXPECT_THAT(error("version: 1\nconditional: [ { family: sanitizer } ]\n"),
              HasSubstr("unknown conditional mechanism family"));
  EXPECT_THAT(error("version: 1\nallowlist: [ { name: f, discharges: [null], "
                    "owner: me } ]\n"),
              HasSubstr("missing required key 'justification'"));
  EXPECT_THAT(error("version: 1\nallowlist: [ { name: f, discharges: [null], "
                    "justification: ok } ]\n"),
              HasSubstr("missing required key 'owner'"));
  EXPECT_THAT(error("version: 1\nallowlist: [ { name: f, discharges: [null], "
                    "justification: ' ', owner: me } ]\n"),
              HasSubstr("needs a 'justification'"));
  EXPECT_THAT(error("version: 1\nallowlist: [ { usr: 'c:@F@f', "
                    "discharges: [null], justification: ok, owner: me } ]\n"),
              HasSubstr("cannot name a USR"));
  EXPECT_THAT(error("version: 1\nallowlist: [ { discharges: [null], "
                    "justification: ok, owner: me } ]\n"),
              HasSubstr("needs a 'name'"));
  EXPECT_THAT(error("version: 1\nallowlist: [ { name: f, discharges: [nul], "
                    "justification: ok, owner: me } ]\n"),
              HasSubstr("discharges 'nul'"));
  for (llvm::StringRef Name : {"'*'", "'*::get'", "'W*::get'", "'?'"})
    EXPECT_THAT(error(("version: 1\nallowlist: [ { name: " + Name +
                       ", discharges: [null], justification: ok, owner: me "
                       "} ]\n")
                          .str()),
                HasSubstr("needs a literal leading scope"));
  EXPECT_THAT(error("version: 1\nallowlist:\n"
                    "  - { name: f, discharges: [null], justification: a, "
                    "owner: b }\n"
                    "  - { name: f, discharges: [bounds], justification: c, "
                    "owner: d }\n"),
              HasSubstr("'f' is listed twice"));
  // Distinct files make distinct entries.
  EXPECT_EQ(error("version: 1\nallowlist:\n"
                  "  - { name: f, file: a.cpp, discharges: [null], "
                  "justification: a, owner: b }\n"
                  "  - { name: f, file: b.cpp, discharges: [null], "
                  "justification: c, owner: d }\n"),
            "");
  EXPECT_THAT(error("version: 1\ncomponents: [ { name: A, paths: [a] }, "
                    "{ name: A, paths: [b] } ]\n"),
              HasSubstr("defined twice"));
  EXPECT_THAT(error("version: 1\nconditional: [ { family: webkit-checked, "
                    "expectations: [ { file: missing } ] } ]\n"),
              HasSubstr("cannot read the expectations file"));
  EXPECT_THAT(error("version: 1\nallowlist: [ { name: '::f', "
                    "discharges: [null], justification: ok, owner: me } ]\n"),
              HasSubstr("needs a literal leading scope"));
  EXPECT_THAT(error("version: 1\nallowlist: [ { name: f, "
                    "discharges: [null, null], justification: ok, owner: me "
                    "} ]\n"),
              HasSubstr("discharges 'null' twice"));
  EXPECT_THAT(error("version: 1\nexclude: [ '' ]\n"), HasSubstr("it is empty"));
  // A global operator, escaped, has a literal leading scope.
  EXPECT_EQ(error("version: 1\nallowlist: [ { name: 'operator\\*', "
                  "discharges: [null], justification: ok, owner: me } ]\n"),
            "");
}

TEST_F(UnsafetyScoreConfigTest, RootsAndPrefixes) {
  llvm::Expected<UnsafetyScoreConfig> C = parse("version: 1\nroot: /\n");
  ASSERT_THAT_EXPECTED(C, llvm::Succeeded());
  EXPECT_TRUE(C->isUnderRoot("/p/a.cpp"));
  EXPECT_EQ(C->relativePath("/p/a.cpp"), "p/a.cpp");
  C = parse("version: 1\nroot: /nonexistent/dir/\n");
  ASSERT_THAT_EXPECTED(C, llvm::Succeeded());
  EXPECT_EQ(C->relativePath("/nonexistent/dir/a.cpp"), "a.cpp");
  // A prefix names a directory, with or without its '/'.
  Files["/project/Tools/expectations"] = "a.cpp\n";
  C = parse("version: 1\nconditional: [ { family: webkit-checked, "
            "expectations: [ { file: expectations, prefix: src } ] } ]\n");
  ASSERT_THAT_EXPECTED(C, llvm::Succeeded());
  EXPECT_FALSE(C->isInForce(Mechanism::WebKitChecked, "src/a.cpp"));
}

//===----------------------------------------------------------------------===//
// Reports
//===----------------------------------------------------------------------===//

class UnsafetyScoreReportFixture : public ::testing::Test {
protected:
  /// The entity named \p Name, declared in \p File, created on first use.
  EntityId entity(llvm::StringRef Name, llvm::StringRef File = "/p/a.cpp",
                  bool Internal = false) {
    std::string Key = Name.str() + "@" + File.str();
    auto It = Ids.find(Key);
    if (It != Ids.end())
      return It->second;
    EntityId Id = Table.getId(EntityName("c:" + Key, "", {}));
    Ids.emplace(Key, Id);
    R.Entities.push_back({Id, Name.str(), file(File), Internal});
    llvm::sort(R.Entities, [](const ChargedEntity &L, const ChargedEntity &R) {
      return L.Id < R.Id;
    });
    return Id;
  }

  unsigned file(llvm::StringRef Path) {
    auto It = llvm::find(R.Files, Path);
    if (It != R.Files.end())
      return It - R.Files.begin();
    R.Files.push_back(Path.str());
    return R.Files.size() - 1;
  }

  unsigned set(std::vector<EntityId> Set) {
    llvm::sort(Set);
    R.Owners.push_back(Set);
    return R.Owners.size() - 1;
  }

  ChargedObligation &body(llvm::StringRef File, ObligationCategory Cat,
                          std::vector<EntityId> Owners,
                          Mechanism By = Mechanism::None) {
    ChargedObligation C;
    C.At = {file(File), unsigned(R.Charges.size() + 1), 1, 0, 0};
    C.Category = Cat;
    C.By = By;
    C.Owners = set(std::move(Owners));
    return R.Charges.emplace_back(std::move(C));
  }

  unsigned row(ExportCounts Counts) {
    R.Counts.push_back(Counts);
    return R.Counts.size() - 1;
  }

  ChargedObligation &charge(ChargeOrigin Origin, llvm::StringRef File,
                            EntityId Callee, ExportCounts Counts) {
    ChargedObligation C;
    C.Origin = Origin;
    C.At = {file(File), unsigned(R.Charges.size() + 1), 1, 0, 0};
    C.Callee = Callee;
    C.Param = 0;
    C.Counts = row(Counts);
    return R.Charges.emplace_back(std::move(C));
  }

  llvm::Expected<UnsafetyScoreReport>
  tryReport(llvm::StringRef ConfigText,
            UnsafetyScoreHeatMap *HeatMap = nullptr) {
    llvm::Expected<UnsafetyScoreConfig> C = UnsafetyScoreConfig::parse(
        ConfigText, "/p/config.yaml",
        [&](llvm::StringRef) -> llvm::Expected<std::string> {
          return Expectations;
        });
    if (!C)
      return C.takeError();
    return computeUnsafetyScoreReport(R, *C, 0, HeatMap);
  }

  /// The heat map of the report under \p ConfigText.
  UnsafetyScoreHeatMap heatMap(llvm::StringRef ConfigText) {
    UnsafetyScoreHeatMap H;
    if (llvm::Expected<UnsafetyScoreReport> Rep = tryReport(ConfigText, &H);
        !Rep)
      ADD_FAILURE() << llvm::toString(Rep.takeError());
    return H;
  }

  UnsafetyScoreReport report(llvm::StringRef ConfigText) {
    llvm::Expected<UnsafetyScoreReport> Rep = tryReport(ConfigText);
    if (!Rep) {
      ADD_FAILURE() << llvm::toString(Rep.takeError());
      return {};
    }
    return std::move(*Rep);
  }

  static const ScoreCell &cell(const ScoreSection &S, llvm::StringRef Category,
                               llvm::StringRef Outcome) {
    static const ScoreCell None;
    auto Row = S.Matrix.find(Category.str());
    if (Row == S.Matrix.end())
      return None;
    auto It = Row->second.find(Outcome.str());
    return It == Row->second.end() ? None : It->second;
  }

  static const UnsafetyScoreReport::Component *
  component(const UnsafetyScoreReport &Rep, llvm::StringRef Name) {
    for (const UnsafetyScoreReport::Component &C : Rep.Components)
      if (C.Name == Name)
        return &C;
    return nullptr;
  }

  static bool warns(const UnsafetyScoreReport &Rep, llvm::StringRef What) {
    return llvm::any_of(Rep.Warnings, [&](const std::string &W) {
      return llvm::StringRef(W).contains(What);
    });
  }

  EntityIdTable Table;
  std::map<std::string, EntityId> Ids;
  UnsafetyScoreResult R;
  std::string Expectations = "excluded/Old.cpp\n";

  static constexpr auto Null = ObligationCategory::Null;
  static constexpr auto Lifetime = ObligationCategory::Lifetime;
  static constexpr auto Bounds = ObligationCategory::Bounds;
  static constexpr auto Escape = ObligationCategory::Escape;
};

TEST_F(UnsafetyScoreReportFixture, WeighsVerdicts) {
  EntityId F = entity("f");
  body("/p/a.cpp", Null, {F});
  body("/p/a.cpp", Bounds, {F});
  body("/p/a.cpp", Null, {F}, Mechanism::KnownNonNull);
  body("/p/a.cpp", Null, {F}, Mechanism::Sanitizer);
  body("/p/a.cpp", Bounds, {F}, Mechanism::SafeBuffersOptOut);
  ChargedObligation &Ind = R.Charges.emplace_back();
  Ind.Origin = ChargeOrigin::IndirectCall;
  Ind.At = {0, 99, 1, 0, 0};
  Ind.Owners = set({F});
  UnsafetyScoreReport Rep = report(R"(
version: 1
weights:
  categories: { bounds: 1500 }
  indirect_call: { base: 100 }
)");
  // Null 1000 + Bounds 1500 + suppressed Bounds 1500 + the indirect call.
  EXPECT_EQ(Rep.Total.Penalty, 4100u);
  EXPECT_EQ(Rep.Total.Obligations, 5u);
  EXPECT_EQ(Rep.Total.Unsafe, 3u);
  EXPECT_EQ(Rep.Total.Suppressed, 1u);
  EXPECT_EQ(Rep.Total.Indirect.Calls, 1u);
  EXPECT_EQ(Rep.Total.Indirect.Penalty, 100u);
  EXPECT_EQ(cell(Rep.Total, "null", "discharged:known-non-null").Credit, 1000u);
  EXPECT_EQ(cell(Rep.Total, "null", "trapped:sanitizer").Penalty, 0u);
  EXPECT_EQ(
      cell(Rep.Total, "bounds", "suppressed:safe-buffers-opt-out").Penalty,
      1500u);
  EXPECT_EQ(Rep.Total.Suppressions["safe-buffers-opt-out"].Penalty, 1500u);
  ASSERT_EQ(Rep.TopFunctions.size(), 1u);
  EXPECT_EQ(Rep.TopFunctions[0].Name, "f");
  EXPECT_EQ(Rep.TopFunctions[0].Penalty, 4100u);
  // A weight of 0 still counts what costs.
  Rep = report("version: 1\nweights: { default: 0 }\n");
  EXPECT_EQ(Rep.Total.byCategory()["null"].Obligations, 1u);
}

TEST_F(UnsafetyScoreReportFixture, WarnsOnSaturation) {
  EntityId F = entity("f");
  body("/p/a.cpp", Null, {F});
  body("/p/a.cpp", Null, {F});
  UnsafetyScoreReport Rep =
      report("version: 1\nweights: { default: 18446744073709551615 }\n");
  EXPECT_EQ(Rep.Total.Penalty, std::numeric_limits<uint64_t>::max());
  EXPECT_TRUE(warns(Rep, "saturated"));
}

TEST_F(UnsafetyScoreReportFixture, ConditionalMechanismsInForce) {
  EntityId F = entity("f");
  for (llvm::StringRef File :
       {"/p/in.cpp", "/p/excluded/Old.cpp", "/p/excluded/Glob.cpp"}) {
    body(File, Lifetime, {F}).Conditional = {
        {Mechanism::WebKitRefCounted, false},
        {Mechanism::WebKitChecked, false}};
    body(File, Lifetime, {F}).Conditional = {
        {Mechanism::WebKitRefCounted, true}};
  }
  UnsafetyScoreReport Rep = report(R"(
version: 1
root: /p
conditional:
  - family: webkit-ref-counted
    excluded_files: [ "excluded/Glob*", "nothing/*" ]
    expectations: [ { file: expectations } ]
)");
  EXPECT_EQ(Rep.InForce, std::vector<std::string>{"webkit-ref-counted"});
  // In force in in.cpp only: one discharged, one suppressed; the other files
  // are charged both.
  EXPECT_EQ(
      cell(Rep.Total, "lifetime", "discharged:webkit-ref-counted").Obligations,
      1u);
  EXPECT_EQ(Rep.Total.Suppressions["webkit-ref-counted"].Obligations, 1u);
  EXPECT_EQ(Rep.Total.Penalty, 5000u);
  EXPECT_EQ(Rep.Total.Counterfactuals["webkit-ref-counted"].Obligations, 2u);
  EXPECT_EQ(Rep.Total.Counterfactuals["webkit-checked"].Obligations, 2u);
  // The pattern that matches no file.
  EXPECT_TRUE(warns(Rep, "'excluded_files' pattern 'nothing/*'"));
  EXPECT_FALSE(warns(Rep, "'excluded/Glob*'"));
}

TEST_F(UnsafetyScoreReportFixture, ExpectationsThatMatchNothing) {
  EntityId F = entity("f");
  body("/p/src/a.cpp", Null, {F});
  llvm::StringRef Config = R"(
version: 1
root: /p
conditional:
  - family: webkit-checked
    expectations: [ { file: expectations, prefix: src/ } ]
exclude: [ "gone/**" ]
)";
  Expectations = "a.cpp\n# a comment\nmissing.cpp\n";
  UnsafetyScoreReport Rep = report(Config);
  EXPECT_TRUE(warns(Rep, "expectations:3: 'src/missing.cpp' matches no file"));
  EXPECT_FALSE(warns(Rep, "src/a.cpp"));
  EXPECT_TRUE(warns(Rep, "'exclude' pattern 'gone/**' matches no file"));
  // A wrong prefix: no line matches.
  Expectations = "Source/a.cpp\nSource/b.cpp\n";
  llvm::Expected<UnsafetyScoreReport> Bad = tryReport(Config);
  ASSERT_THAT_EXPECTED(Bad, llvm::Failed());
}

TEST_F(UnsafetyScoreReportFixture, FilesOutsideTheRoot) {
  EntityId F = entity("f");
  body("/p/a.cpp", Null, {F});
  body("/usr/include/x.h", Null, {F});
  body("/other/y.h", Null, {F});
  UnsafetyScoreReport Rep = report(R"(
version: 1
root: /p
components:
  - { name: Outside, paths: [ "/other/**" ] }
)");
  EXPECT_TRUE(warns(Rep, "2 of 3 files are not under the root '/p'"));
  ASSERT_TRUE(component(Rep, "Outside"));
  EXPECT_EQ(component(Rep, "Outside")->Total.Penalty, 1000u);
}

TEST_F(UnsafetyScoreReportFixture, CountsExportsAtCalls) {
  EntityId F = entity("f");
  EntityId G = entity("g");
  ExportCounts Row;
  Row[ExportCounts::CastArgument] = 2;
  Row[ExportCounts::UnionOpaque] = 1;
  Row[ExportCounts::LifetimeArgument] = 3;
  ChargedObligation &Call = charge(ChargeOrigin::Call, "/p/a.cpp", G, Row);
  Call.LifetimeBy = Mechanism::LifetimeSafety;
  Call.Owners = set({F});
  UnsafetyScoreReport Rep = report("version: 1\n");
  EXPECT_EQ(Rep.Total.Penalty, 3000u);
  EXPECT_EQ(
      cell(Rep.Total, "lifetime", "discharged:lifetime-safety").Obligations,
      3u);
  EXPECT_EQ(cell(Rep.Total, "cast", "unsafe").Obligations, 2u);
  EXPECT_EQ(cell(Rep.Total, "union", "unsafe").Obligations, 1u);
  EXPECT_EQ(Rep.Total.Origins["call"].Obligations, 3u);
}

TEST_F(UnsafetyScoreReportFixture, OpenApi) {
  EntityId Api = entity("WebKit::WKPageLoad");
  EntityId Other = entity("helper");
  ExportCounts Row;
  Row[ExportCounts::CastArgument] = 1;
  charge(ChargeOrigin::ApiFallback, "/p/src/a.cpp", Api, Row);
  charge(ChargeOrigin::ApiFallback, "/p/src/b.cpp", Other, Row);
  charge(ChargeOrigin::ApiFallback, "/p/api/c.cpp", Other, Row);
  charge(ChargeOrigin::BodyFallback, "/p/src/b.cpp", Other, Row);
  EXPECT_EQ(report("version: 1\n").Total.Penalty, 1000u);
  EXPECT_EQ(report("version: 1\nopen_api: { all: true }\n").Total.Penalty,
            4000u);
  UnsafetyScoreReport Rep = report(R"(
version: 1
root: /p
open_api: { paths: [ "api/*" ], functions: [ "WebKit::WK*" ] }
)");
  EXPECT_EQ(Rep.Total.Penalty, 3000u);
  EXPECT_EQ(cell(Rep.Total, "cast", "not-counted").Obligations, 1u);
}

TEST_F(UnsafetyScoreReportFixture, AllowlistByOwners) {
  EntityId Get = entity("WTF::RefPtr::get", "/p/RefPtr.h");
  EntityId Lambda =
      entity("WTF::RefPtr::get::(lambda)::operator()", "/p/RefPtr.h");
  EntityId Use = entity("use");
  // In every instantiation of RefPtr::get, and in a lambda in it.
  body("/p/RefPtr.h", Null, {Get, Lambda});
  body("/p/RefPtr.h", Bounds, {Get});
  // Shared by RefPtr::get and a function that is not allowlisted.
  body("/p/RefPtr.h", Null, {Get, Use});
  body("/p/a.cpp", Null, {Use});
  UnsafetyScoreReport Rep = report(R"(
version: 1
allowlist:
  - name: WTF::RefPtr
    discharges: [ null, lifetime ]
    justification: Trusted.
    owner: me
  - name: WTF::*
    discharges: [ bounds ]
    justification: A class of WTF.
    owner: you
  - name: Gone::Away
    discharges: [ null ]
    justification: Was trusted.
    owner: them
)");
  ASSERT_EQ(Rep.Allowlist.size(), 3u);
  EXPECT_EQ(Rep.Allowlist[0].Obligations, 1u);
  EXPECT_EQ(Rep.Allowlist[0].Entities, 2u);
  EXPECT_EQ(Rep.Allowlist[0].Files, 1u);
  EXPECT_EQ(Rep.Allowlist[0].Examples.size(), 2u);
  // `*` does not cross `::`: WTF::* is the classes of WTF, and their members.
  EXPECT_EQ(Rep.Allowlist[1].Obligations, 1u);
  EXPECT_EQ(Rep.Allowlist[2].Entities, 0u);
  EXPECT_TRUE(warns(Rep, "'Gone::Away'"));
  // The shared Null and the Null in use cost.
  EXPECT_EQ(Rep.Total.Penalty, 2000u);
}

TEST_F(UnsafetyScoreReportFixture, AllowlistByCallee) {
  EntityId Ctor = entity("WTF::RefPtr::RefPtr", "/p/RefPtr.h");
  EntityId Adopt = entity("WTF::adoptRef", "/p/RefPtr.h");
  EntityId Leak = entity("WebCore::leak");
  EntityId Use = entity("use");
  ExportCounts Row;
  Row[ExportCounts::CastArgument] = 2;
  Row[ExportCounts::LifetimeArgument] = 1;
  ExportCounts OwnRow;
  OwnRow[ExportCounts::CastArgument] = 1;
  // The constructor exports one Cast itself and forwards to adoptRef...
  ChargedObligation &Trusted =
      charge(ChargeOrigin::Call, "/p/a.cpp", Ctor, Row);
  Trusted.Owners = set({Use});
  Trusted.Own = row(OwnRow);
  Trusted.Through = set({Adopt});
  // ... or to an untrusted function.
  ChargedObligation &Untrusted =
      charge(ChargeOrigin::Call, "/p/a.cpp", Ctor, Row);
  Untrusted.Owners = set({Use});
  Untrusted.Own = row(OwnRow);
  Untrusted.Through = set({Adopt, Leak});
  // ... or through too many to list.
  ChargedObligation &Truncated =
      charge(ChargeOrigin::BodyFallback, "/p/RefPtr.h", Ctor, Row);
  Truncated.Own = row(OwnRow);
  Truncated.ThroughTruncated = true;
  UnsafetyScoreReport Rep = report(R"(
version: 1
allowlist:
  - name: WTF
    discharges: [ cast, lifetime ]
    justification: Trusted.
    owner: me
)");
  // All of the first; the own Cast of the others.
  EXPECT_EQ(Rep.Allowlist[0].Obligations, 3u + 1u + 1u);
  EXPECT_EQ(Rep.Total.Penalty, 2u * 2000u);
  EXPECT_EQ(cell(Rep.Total, "lifetime", "unsafe").Obligations, 2u);
  EXPECT_EQ(cell(Rep.Total, "cast", "unsafe").Obligations, 2u);
}

TEST_F(UnsafetyScoreReportFixture, AllowlistOfInternalEntities) {
  EntityId Trusted = entity("WebCore::(anonymous namespace)::helper",
                            "/p/WebCore/trusted.cpp", /*Internal=*/true);
  EntityId Other = entity("WebCore::(anonymous namespace)::helper",
                          "/p/WebCore/other.cpp", /*Internal=*/true);
  body("/p/WebCore/trusted.cpp", Null, {Trusted});
  body("/p/WebCore/other.cpp", Null, {Other});
  // Without a file, no internal entity matches.
  UnsafetyScoreReport Rep = report(R"(
version: 1
root: /p
allowlist:
  - name: "WebCore::(anonymous namespace)::helper"
    discharges: [ null ]
    justification: Checks.
    owner: me
)");
  EXPECT_EQ(Rep.Allowlist[0].Entities, 0u);
  EXPECT_TRUE(warns(Rep, "matches 2 with internal linkage"));
  Rep = report(R"(
version: 1
root: /p
allowlist:
  - name: "WebCore::(anonymous namespace)::helper"
    file: WebCore/trusted.cpp
    discharges: [ null ]
    justification: Checks.
    owner: me
)");
  EXPECT_EQ(Rep.Allowlist[0].Entities, 1u);
  EXPECT_EQ(Rep.Allowlist[0].Files, 1u);
  EXPECT_EQ(Rep.Allowlist[0].Obligations, 1u);
  EXPECT_EQ(Rep.Total.Penalty, 1000u);
  ASSERT_EQ(Rep.TopFunctions.size(), 1u);
  EXPECT_EQ(Rep.TopFunctions[0].Name,
            "WebCore::(anonymous namespace)::helper (WebCore/other.cpp)");
}

TEST_F(UnsafetyScoreReportFixture, ComponentsAndExclusions) {
  EntityId F = entity("f");
  body("/p/Source/WebCore/page/Page.cpp", Null, {F});
  body("/p/Source/WebCore/dom/Node.cpp", Null, {F});
  body("/p/Source/WebCore/dom/Node.cpp", Null, {F});
  body("/p/Source/WTF/Vector.h", Null, {F});
  body("/p/Source/ThirdParty/z.c", Null, {F});
  UnsafetyScoreReport Rep = report(R"(
version: 1
root: /p
components:
  - { name: WebCore/dom, paths: [ "Source/WebCore/dom/**" ] }
  - { name: WebCore, paths: [ "Source/WebCore/**" ] }
  - { name: Tie, paths: [ "Source/WebCore/page/*" ] }
  - { name: Tie2, paths: [ "Source/WebCore/page/**" ] }
exclude: [ "Source/ThirdParty/**" ]
)");
  EXPECT_EQ(Rep.Total.Penalty, 4000u);
  EXPECT_EQ(Rep.Excluded.Penalty, 1000u);
  ASSERT_TRUE(component(Rep, "WebCore"));
  EXPECT_EQ(component(Rep, "WebCore")->Total.Penalty, 2000u);
  EXPECT_EQ(component(Rep, "WebCore/dom")->Total.Penalty, 2000u);
  EXPECT_EQ(component(Rep, "Tie")->Total.Penalty, 1000u);
  EXPECT_TRUE(warns(Rep, "components 'Tie' and 'Tie2' match"));
  EXPECT_EQ(component(Rep, "(unassigned)")->Total.Penalty, 1000u);
  ASSERT_FALSE(Rep.TopFiles.empty());
  EXPECT_EQ(Rep.TopFiles[0].Name, "Source/WebCore/dom/Node.cpp");
  EXPECT_EQ(Rep.TopFiles[0].Component, "WebCore/dom");
}

TEST_F(UnsafetyScoreReportFixture, ComparesWithABaseline) {
  EntityId Get = entity("WTF::RefPtr::get");
  EntityId Use = entity("use");
  body("/p/RefPtr.h", Null, {Get});
  body("/p/a.cpp", Null, {Use});
  body("/p/a.cpp", Lifetime, {Use});
  llvm::StringRef Base = "version: 1\n";
  UnsafetyScoreReport BaseReport = report(Base);
  BaseReport.LinkUnit = "lu";
  llvm::json::Value Baseline = toJSON(BaseReport);

  // Same configuration, more code: the code explains everything.
  body("/p/a.cpp", Null, {Use});
  UnsafetyScoreReport Rep = report(Base);
  Rep.LinkUnit = "lu";
  ASSERT_THAT_ERROR(compareWithBaseline(Rep, Baseline), llvm::Succeeded());
  ASSERT_TRUE(Rep.Compared);
  EXPECT_FALSE(Rep.Compared->ConfigChanged);
  EXPECT_EQ(Rep.Compared->Penalty.delta(), 1000);
  EXPECT_EQ(Rep.Compared->Categories["null"].delta(), 1000);
  EXPECT_EQ(Rep.Compared->Attribution,
            (std::map<std::string, int64_t>{{"code", 1000}}));
  EXPECT_FALSE(warns(Rep, "link unit"));

  // An allowlist entry: the drop is the configuration's.
  llvm::StringRef Allowing = R"(
version: 1
allowlist:
  - { name: WTF::RefPtr, discharges: [null], justification: x, owner: y }
)";
  Rep = report(Allowing);
  ASSERT_THAT_ERROR(compareWithBaseline(Rep, Baseline), llvm::Succeeded());
  EXPECT_TRUE(Rep.Compared->ConfigChanged);
  EXPECT_EQ(Rep.Compared->ChangedSections,
            std::vector<std::string>{"allowlist"});
  EXPECT_EQ(Rep.Compared->Penalty.delta(), 0);
  EXPECT_EQ(Rep.Compared->AllowlistCredit.delta(), 1000);
  EXPECT_EQ(Rep.Compared->Attribution["allowlist"], -1000);
  EXPECT_EQ(Rep.Compared->Attribution["code"], 1000);
  EXPECT_FALSE(Rep.Compared->WeightsChanged);
  // Another link unit.
  EXPECT_TRUE(warns(Rep, "the baseline is a report of link unit 'lu'"));

  // Exactly, with the report of the current code under the configuration of
  // the baseline.
  UnsafetyScoreReport Rescored = report(Base);
  Rep = report(Allowing);
  ASSERT_THAT_ERROR(compareWithBaseline(Rep, Baseline, &Rescored),
                    llvm::Succeeded());
  EXPECT_TRUE(Rep.Compared->Exact);
  EXPECT_EQ(Rep.Compared->Attribution, (std::map<std::string, int64_t>{
                                           {"code", 1000}, {"config", -1000}}));

  // Weights: the costing obligations rescored under the old ones.
  Rep = report("version: 1\nweights: { categories: { lifetime: 5000 } }\n");
  ASSERT_THAT_ERROR(compareWithBaseline(Rep, Baseline), llvm::Succeeded());
  EXPECT_TRUE(Rep.Compared->WeightsChanged);
  EXPECT_EQ(Rep.Compared->Penalty.delta(), 5000);
  EXPECT_EQ(Rep.Compared->Attribution["weights"], 4000);
  EXPECT_EQ(Rep.Compared->Attribution["code"], 1000);

  // Exclusions.
  Rep = report("version: 1\nroot: /p\nexclude: [ RefPtr.h ]\n");
  ASSERT_THAT_ERROR(compareWithBaseline(Rep, Baseline), llvm::Succeeded());
  EXPECT_EQ(Rep.Compared->ExcludedPenalty.delta(), 1000);
  EXPECT_EQ(Rep.Compared->Attribution["exclude"], -1000);
  EXPECT_EQ(Rep.Compared->Attribution["code"], 1000);

  EXPECT_THAT_ERROR(compareWithBaseline(Rep, llvm::json::Object{}),
                    llvm::Failed());
}

TEST_F(UnsafetyScoreReportFixture, ComparesWithABaselineOfAnOlderAnalysis) {
  EntityId Use = entity("use");
  body("/p/a.cpp", Null, {Use});
  llvm::StringRef Config =
      "version: 1\nweights: { categories: { union: 2000 } }\n";
  UnsafetyScoreReport BaseReport = report(Config);
  llvm::json::Value Baseline = toJSON(BaseReport);
  // A report of the first version of the analysis, which had no Union or
  // Escape category, nor recorded its version, and weighed the unprotected
  // levels of indirect calls.
  llvm::json::Object &Root = *Baseline.getAsObject();
  Root.erase("analysis_version");
  llvm::json::Object *Weights = Root.getObject("config")->getObject("weights");
  Weights->getObject("categories")->erase("union");
  Weights->getObject("categories")->erase("escape");
  (*Weights->getObject("indirect_call"))["per_level"] = 250;

  body("/p/a.cpp", Null, {Use});
  UnsafetyScoreReport Rep = report(Config);
  ASSERT_THAT_ERROR(compareWithBaseline(Rep, Baseline), llvm::Succeeded());
  // The missing category has the current weight; the analysis, not the
  // code, explains the change.
  EXPECT_FALSE(Rep.Compared->WeightsChanged);
  EXPECT_EQ(Rep.Compared->BaselineAnalysisVersion, 1u);
  EXPECT_EQ(Rep.Compared->Attribution,
            (std::map<std::string, int64_t>{{"analysis", 1000}}));
  std::string Text;
  llvm::raw_string_ostream OS(Text);
  printText(OS, Rep);
  EXPECT_NE(Text.find("the analysis changed (version 1 -> " +
                      std::to_string(UnsafetyScoreAnalysisVersion) + ")"),
            std::string::npos);

  // Any other missing category is an error.
  Root.getObject("config")
      ->getObject("weights")
      ->getObject("categories")
      ->erase("null");
  EXPECT_THAT_ERROR(compareWithBaseline(Rep, Baseline), llvm::Failed());
}

TEST_F(UnsafetyScoreReportFixture, ShowsTheSystemRoots) {
  body("/p/a.cpp", Null, {entity("use")});
  llvm::StringRef Config = "version: 1\nroot: /p\n";
  SystemRoot SDK{"/sdk", SystemRootKind::Sysroot, "macosx27.0 27.0"};
  SystemRoot LibCxx{"/tc/include/c++/v1", SystemRootKind::ToolchainLibcxx,
                    "clang 24"};
  SystemRoot Given{"/p/third", SystemRootKind::Given};
  R.SystemRoots = {{{SDK, LibCxx, Given}, 2}};
  UnsafetyScoreReport One = report(Config);
  EXPECT_EQ(One.TranslationUnits, 2u);
  ASSERT_EQ(One.SystemRoots.size(), 1u);
  // A given root is identified by its path relative to the root.
  EXPECT_EQ(One.SystemRoots[0].Roots[2].Identity, "third");
  EXPECT_FALSE(warns(One, "system roots"));
  std::string Text;
  llvm::raw_string_ostream OS(Text);
  printText(OS, One);
  EXPECT_NE(Text.find("translation units: 2\n"), std::string::npos);
  EXPECT_NE(Text.find("system roots (2 translation units): /sdk (sysroot), "
                      "/tc/include/c++/v1 (toolchain-libcxx), "
                      "/p/third (given)\n"),
            std::string::npos);
  llvm::json::Value Baseline = toJSON(One);
  const llvm::json::Object *Root = Baseline.getAsObject();
  EXPECT_EQ(Root->getInteger("translation_units"), 2);
  const llvm::json::Array *Sets = Root->getArray("system_roots");
  ASSERT_TRUE(Sets && Sets->size() == 1);
  EXPECT_EQ(
      (*Sets)[0],
      llvm::json::Value(llvm::json::Object{
          {"translation_units", 2},
          {"roots", llvm::json::Array{
                        llvm::json::Object{{"path", "/sdk"},
                                           {"kind", "sysroot"},
                                           {"identity", "macosx27.0 27.0"}},
                        llvm::json::Object{{"path", "/tc/include/c++/v1"},
                                           {"kind", "toolchain-libcxx"},
                                           {"identity", "clang 24"}},
                        llvm::json::Object{{"path", "/p/third"},
                                           {"kind", "given"},
                                           {"identity", "third"}}}}}));

  // The same roots elsewhere (another checkout, another place of the same
  // SDK) change nothing.
  R.SystemRoots = {{{{"/other/sdk", SystemRootKind::Sysroot, "macosx27.0 27.0"},
                     {"/other/tc/include/c++/v1",
                      SystemRootKind::ToolchainLibcxx, "clang 24"}},
                    1},
                   {{{"/other/sdk", SystemRootKind::Sysroot, "macosx27.0 27.0"},
                     {"/other/tc/include/c++/v1",
                      SystemRootKind::ToolchainLibcxx, "clang 24"},
                     {"/q/third", SystemRootKind::Given}},
                    1}};
  UnsafetyScoreReport Moved = report("version: 1\nroot: /q\n");
  // But not the same in every translation unit.
  EXPECT_TRUE(warns(Moved, "2 different sets of system roots"));
  R.SystemRoots.erase(R.SystemRoots.begin());
  Moved = report("version: 1\nroot: /q\n");
  ASSERT_THAT_ERROR(compareWithBaseline(Moved, Baseline), llvm::Succeeded());
  EXPECT_FALSE(Moved.Compared->SystemRootsChanged);

  // Another SDK is a change of the environment, which explains the rest.
  R.SystemRoots = {
      {{{"/sdk", SystemRootKind::Sysroot, "macosx28.0 28.0"}, LibCxx, Given},
       2}};
  UnsafetyScoreReport Two = report(Config);
  ASSERT_THAT_ERROR(compareWithBaseline(Two, Baseline), llvm::Succeeded());
  EXPECT_TRUE(Two.Compared->SystemRootsChanged);
  EXPECT_FALSE(Two.Compared->BaselineAnalysisVersion);
  EXPECT_TRUE(Two.Compared->Attribution.count("environment"));
  EXPECT_FALSE(Two.Compared->Attribution.count("code"));
  Text.clear();
  printText(OS, Two);
  EXPECT_NE(Text.find("the environment changed: other system roots\n"),
            std::string::npos);

  // Roots that do not look like what their kind says are warned about.
  R.SystemRoots = {{{{"/p", SystemRootKind::Sysroot, "", /*Unexpected=*/true},
                     {"/p/inc", SystemRootKind::Builtin, "clang 24",
                      /*Unexpected=*/true}},
                    1}};
  UnsafetyScoreReport Odd = report(Config);
  EXPECT_TRUE(warns(Odd, "the sysroot '/p' has neither SDKSettings.json nor "
                         "usr/include"));
  EXPECT_TRUE(warns(Odd, "the builtin headers '/p/inc' have no stddef.h"));
}

TEST_F(UnsafetyScoreReportFixture, WritesAmountsAsStrings) {
  EntityId F = entity("f");
  body("/p/a.cpp", Null, {F});
  llvm::json::Value V = toJSON(
      report("version: 1\nweights: { default: 18446744073709551615 }\n"));
  const llvm::json::Object *Total = V.getAsObject()->getObject("total");
  ASSERT_TRUE(Total);
  EXPECT_EQ(Total->getString("penalty"), "18446744073709551615");
}

TEST_F(UnsafetyScoreReportFixture, AllowlistOfEscapedOperators) {
  EntityId Star = entity("WTF::RefPtr::operator*", "/p/RefPtr.h");
  body("/p/RefPtr.h", Null, {Star});
  UnsafetyScoreReport Rep = report(R"(
version: 1
allowlist:
  - name: 'WTF::RefPtr::operator\*'
    discharges: [ null ]
    justification: Trusted.
    owner: me
)");
  EXPECT_EQ(Rep.Allowlist[0].Obligations, 1u);
  EXPECT_EQ(Rep.Total.Penalty, 0u);
}

TEST_F(UnsafetyScoreReportFixture, AllowlistThroughSeveralEntries) {
  EntityId Get = entity("WTF::RefPtr::get", "/p/RefPtr.h");
  EntityId Unwrap = entity("WTF::RawPtrTraits::unwrap", "/p/RefPtr.h");
  EntityId Use = entity("use");
  ExportCounts Row;
  Row[ExportCounts::CastArgument] = 2;
  ExportCounts OwnRow;
  // get forwards both to unwrap, which another entry trusts.
  ChargedObligation &Call = charge(ChargeOrigin::Call, "/p/a.cpp", Get, Row);
  Call.Owners = set({Use});
  Call.Own = row(OwnRow);
  Call.Through = set({Unwrap});
  UnsafetyScoreReport Rep = report(R"(
version: 1
allowlist:
  - name: WTF::RefPtr::get
    discharges: [ cast ]
    justification: Trusted.
    owner: me
  - name: WTF::RawPtrTraits
    discharges: [ cast ]
    justification: Trusted too.
    owner: me
)");
  EXPECT_EQ(Rep.Total.Penalty, 0u);
  EXPECT_EQ(Rep.Allowlist[0].Obligations, 2u);
}

TEST_F(UnsafetyScoreReportFixture, ListsOwnerInvariantsPerClass) {
  // Two specializations of one class template, and another class.
  auto Class = [&](llvm::StringRef Name, llvm::StringRef USR, unsigned Line) {
    EntityId Id = Table.getId(EntityName(("c:" + USR).str(), "", {}));
    unsigned F = file("/p/Vector.h");
    R.Entities.push_back(
        {Id, Name.str(), F, false, DeclarationLocation{F, Line, 8, 0}});
    llvm::sort(R.Entities, [](const ChargedEntity &L, const ChargedEntity &R) {
      return L.Id < R.Id;
    });
    return Id;
  };
  EntityId IntVector = Class("WTF::Vector", "Vector<int>", 3);
  EntityId LongVector = Class("WTF::Vector", "Vector<long>", 3);
  EntityId Buffer = Class("WTF::Buffer", "Buffer", 9);
  EntityId At = entity("WTF::Vector::at", "/p/Vector.h");
  EntityId Data = entity("WTF::Buffer::data", "/p/Vector.h");
  auto Trusting = [&](llvm::StringRef File, ObligationCategory Cat,
                      EntityId Owner, EntityId Class) {
    body(File, Cat, {Owner}, Mechanism::OwnerInvariant).Trusts = Class;
  };
  Trusting("/p/Vector.h", Null, At, IntVector);
  Trusting("/p/Vector.h", Lifetime, At, IntVector);
  Trusting("/p/Vector.h", Lifetime, At, LongVector);
  Trusting("/p/Vector.h", Null, Data, Buffer);
  // What excluded files have is not listed.
  Trusting("/p/third_party/x.cpp", Null, Data, Buffer);
  UnsafetyScoreReport Rep = report(R"(
version: 1
root: /p
exclude: [ "third_party/**" ]
weights: { categories: { lifetime: 2000 } }
)");
  EXPECT_EQ(Rep.Total.Penalty, 0u);
  EXPECT_EQ(cell(Rep.Total, "lifetime", "discharged:owner-invariant").Credit,
            4000u);
  ASSERT_EQ(Rep.OwnerInvariants.size(), 2u);
  const UnsafetyScoreReport::OwnerInvariantCredit &V = Rep.OwnerInvariants[0];
  EXPECT_EQ(V.Name, "WTF::Vector");
  EXPECT_EQ(V.File, "Vector.h");
  EXPECT_EQ(V.Line, 3u);
  EXPECT_EQ(V.Column, 8u);
  EXPECT_EQ(V.Obligations, 3u);
  EXPECT_EQ(V.Penalty, 5000u);
  EXPECT_EQ(Rep.OwnerInvariants[1].Name, "WTF::Buffer");
  EXPECT_EQ(Rep.OwnerInvariants[1].Obligations, 1u);
  EXPECT_EQ(Rep.OwnerInvariants[1].Penalty, 1000u);

  llvm::json::Value J = toJSON(Rep);
  const llvm::json::Object *Credits = J.getAsObject()->getObject("credits");
  ASSERT_TRUE(Credits);
  EXPECT_EQ(Credits->getString("owner_invariant"), "6000");
  const llvm::json::Array *Owners =
      J.getAsObject()->getArray("owner_invariants");
  ASSERT_TRUE(Owners && Owners->size() == 2);
  EXPECT_EQ((*Owners)[0].getAsObject()->getString("name"), "WTF::Vector");
  EXPECT_EQ((*Owners)[0].getAsObject()->getString("credit"), "5000");

  std::string Text;
  llvm::raw_string_ostream OS(Text);
  printText(OS, Rep);
  EXPECT_THAT(Text, HasSubstr("Owner invariants (trusted)\n"));
  EXPECT_THAT(Text, HasSubstr("defined at Vector.h:3:8\n"));
  // The owner classes are trusted annotations nothing checks.
  ASSERT_EQ(Rep.Annotations.size(), 2u);
  EXPECT_EQ(Rep.Annotations[0].Kind, "owner");
  EXPECT_EQ(Rep.Annotations[0].Check, "unchecked");
  EXPECT_TRUE(Rep.Annotations[0].Trusted);
}

TEST_F(UnsafetyScoreReportFixture, ListsTrustedAndUntrustedAnnotations) {
  auto Annotate = [&](EntityId Fn, llvm::StringRef File, unsigned Line,
                      unsigned Param, AnnotationCheck Check) {
    CheckedAnnotation A;
    A.Param = Param;
    A.At = {file(File), Line, 12, 0};
    A.Check = Check;
    R.Annotations.push_back({Fn, A});
  };
  EntityId Keep = entity("keep");
  EntityId Store = entity("store");
  EntityId Lib = entity("lib", "/p/third_party/x.cpp");
  Annotate(Keep, "/p/a.cpp", 3, 0, AnnotationCheck::Checked);
  Annotate(Store, "/p/a.cpp", 5, 1, AnnotationCheck::Fired);
  Annotate(Store, "/p/a.cpp", 5, 2, AnnotationCheck::Disabled);
  // What excluded files have is not listed.
  Annotate(Lib, "/p/third_party/x.cpp", 1, 0, AnnotationCheck::Fired);
  UnsafetyScoreReport Rep = report(R"(
version: 1
root: /p
exclude: [ "third_party/**" ]
)");
  ASSERT_EQ(Rep.Annotations.size(), 3u);
  EXPECT_EQ(Rep.Annotations[0].Name, "keep");
  EXPECT_TRUE(Rep.Annotations[0].Trusted);
  EXPECT_EQ(Rep.Annotations[1].Check, "fired");
  EXPECT_FALSE(Rep.Annotations[1].Trusted);
  EXPECT_EQ(Rep.Annotations[2].Param, 2u);

  llvm::json::Value J = toJSON(Rep);
  const llvm::json::Object *Annotations =
      J.getAsObject()->getObject("annotations");
  ASSERT_TRUE(Annotations);
  const llvm::json::Array *Trusted = Annotations->getArray("trusted");
  const llvm::json::Array *Untrusted = Annotations->getArray("untrusted");
  ASSERT_TRUE(Trusted && Untrusted);
  EXPECT_EQ(Trusted->size(), 1u);
  ASSERT_EQ(Untrusted->size(), 2u);
  EXPECT_EQ((*Untrusted)[0].getAsObject()->getString("check"), "fired");
  EXPECT_EQ((*Untrusted)[0].getAsObject()->getString("kind"), "noescape");

  std::string Text;
  llvm::raw_string_ostream OS(Text);
  printText(OS, Rep);
  EXPECT_THAT(Text, HasSubstr("Trusted annotations\n"
                              "  noescape keep param 0 at a.cpp:3:12: "
                              "checked\n"));
  EXPECT_THAT(Text, HasSubstr("Untrusted annotations (credit withdrawn)\n"
                              "  noescape store param 1 at a.cpp:5:12: "
                              "fired\n"
                              "  noescape store param 2 at a.cpp:5:12: "
                              "disabled\n"));
}

TEST_F(UnsafetyScoreReportFixture, ListsLifetimeBoundCredits) {
  auto Annotate = [&](EntityId Fn, unsigned Line, unsigned Param,
                      AnnotationCheck Check) {
    CheckedAnnotation A;
    A.Kind = AnnotationKind::LifetimeBound;
    A.Param = Param;
    A.At = {file("/p/a.cpp"), Line, 12, 0};
    A.Check = Check;
    R.Annotations.push_back({Fn, A});
  };
  // `pick` is defined, both annotations checked; `get` defined, one not
  // checked; `ext` is outside the link unit.
  EntityId Pick = entity("pick");
  EntityId Get = entity("S::get");
  EntityId Ext = entity("ext", "/p/ext.h");
  for (ChargedEntity &E : R.Entities)
    if (E.Id == Ext)
      E.TrustedAt = DeclarationLocation{file("/p/ext.h"), 2, 6, 0};
  Annotate(Pick, 3, 0, AnnotationCheck::Checked);
  Annotate(Pick, 3, 1, AnnotationCheck::Checked);
  Annotate(Get, 5, ImplicitObjectParam, AnnotationCheck::Disabled);
  EntityId Use = entity("use");
  for (EntityId Callee : {Pick, Pick, Ext})
    body("/p/b.cpp", Lifetime, {Use}, Mechanism::LifetimeBound).Trusts = Callee;
  UnsafetyScoreReport Rep = report("version: 1\nroot: /p\n");
  EXPECT_EQ(Rep.Total.Penalty, 0u);
  EXPECT_EQ(cell(Rep.Total, "lifetime", "discharged:lifetimebound").Credit,
            3000u);
  // Per declaration: the checked ones with what they discharge, the
  // unchecked one outside the link unit likewise, the untrusted one.
  ASSERT_EQ(Rep.Annotations.size(), 3u);
  EXPECT_EQ(Rep.Annotations[0].Kind, "lifetimebound");
  EXPECT_EQ(Rep.Annotations[0].Name, "pick");
  EXPECT_FALSE(Rep.Annotations[0].Param);
  EXPECT_TRUE(Rep.Annotations[0].Trusted);
  EXPECT_EQ(Rep.Annotations[0].Check, "checked");
  EXPECT_EQ(Rep.Annotations[0].Obligations, 2u);
  EXPECT_EQ(Rep.Annotations[0].Credit, 2000u);
  EXPECT_EQ(Rep.Annotations[1].Name, "ext");
  EXPECT_EQ(Rep.Annotations[1].Check, "outside-link-unit");
  EXPECT_EQ(Rep.Annotations[1].Obligations, 1u);
  EXPECT_EQ(Rep.Annotations[2].Name, "S::get");
  EXPECT_FALSE(Rep.Annotations[2].Trusted);
  EXPECT_EQ(Rep.Annotations[2].Check, "disabled");

  llvm::json::Value J = toJSON(Rep);
  EXPECT_EQ(J.getAsObject()->getObject("credits")->getString("lifetimebound"),
            "3000");
  std::string Text;
  llvm::raw_string_ostream OS(Text);
  printText(OS, Rep);
  EXPECT_THAT(Text, HasSubstr("Trusted annotations\n"
                              "  lifetimebound pick at a.cpp:3:12: checked, "
                              "2.000 points (2 obligations)\n"
                              "  lifetimebound ext at ext.h:2:6: unchecked "
                              "(outside the link unit), 1.000 points (1 "
                              "obligation)\n"));
  EXPECT_THAT(Text, HasSubstr("Untrusted annotations (credit withdrawn)\n"
                              "  lifetimebound S::get at a.cpp:5:12: "
                              "disabled\n"));
}

TEST_F(UnsafetyScoreReportFixture, ListsAnnotationsOutsideTheLinkUnit) {
  // A function outside the link unit, declared in two places that the
  // analysis located once, and what holds a pointer to a function.
  auto Declared = [&](llvm::StringRef Name, llvm::StringRef File, unsigned Line,
                      bool Holder) {
    EntityId Id = entity(Name, File);
    for (ChargedEntity &E : R.Entities)
      if (E.Id == Id) {
        E.TrustedAt = DeclarationLocation{file(File), Line, 6, 0};
        E.TrustedHolder = Holder;
      }
    return Id;
  };
  EntityId Ext = Declared("ext", "/p/ext.h", 2, /*Holder=*/false);
  EntityId Fp = Declared("S::fp", "/p/s.h", 7, /*Holder=*/true);
  EntityId Use = entity("use");
  auto Trusting = [&](llvm::StringRef File, ObligationCategory Cat,
                      EntityId Decl) {
    body(File, Cat, {Use}, Mechanism::UncheckedAnnotation).Trusts = Decl;
  };
  Trusting("/p/a.cpp", Escape, Ext);
  Trusting("/p/a.cpp", Escape, Ext);
  Trusting("/p/a.cpp", Null, Ext);
  Trusting("/p/a.cpp", Escape, Fp);
  // What excluded files have is not credited.
  Trusting("/p/third_party/x.cpp", Escape, Fp);
  UnsafetyScoreReport Rep = report(R"(
version: 1
root: /p
exclude: [ "third_party/**" ]
weights: { categories: { escape: 2000 } }
)");
  EXPECT_EQ(Rep.Total.Penalty, 0u);
  EXPECT_EQ(cell(Rep.Total, "escape", "discharged:unchecked-annotation").Credit,
            6000u);
  // Per declaration and kind, by place.
  ASSERT_EQ(Rep.Annotations.size(), 3u);
  const UnsafetyScoreReport::Annotation &N = Rep.Annotations[0];
  EXPECT_EQ(N.Kind, "noescape");
  EXPECT_EQ(N.Name, "ext");
  EXPECT_EQ(N.File, "ext.h");
  EXPECT_EQ(N.Line, 2u);
  EXPECT_FALSE(N.Param);
  EXPECT_TRUE(N.Trusted);
  EXPECT_EQ(N.Check, "outside-link-unit");
  EXPECT_EQ(N.Obligations, 2u);
  EXPECT_EQ(N.Credit, 4000u);
  EXPECT_EQ(Rep.Annotations[1].Kind, "nonnull");
  EXPECT_EQ(Rep.Annotations[1].Credit, 1000u);
  EXPECT_EQ(Rep.Annotations[2].Name, "S::fp");
  EXPECT_EQ(Rep.Annotations[2].Check, "callee-unknown");
  EXPECT_EQ(Rep.Annotations[2].Obligations, 1u);

  llvm::json::Value J = toJSON(Rep);
  EXPECT_EQ(
      J.getAsObject()->getObject("credits")->getString("unchecked_annotation"),
      "7000");
  const llvm::json::Array *Trusted =
      J.getAsObject()->getObject("annotations")->getArray("trusted");
  ASSERT_TRUE(Trusted && Trusted->size() == 3);
  EXPECT_EQ((*Trusted)[0].getAsObject()->getString("check"),
            "outside-link-unit");
  EXPECT_EQ((*Trusted)[0].getAsObject()->getString("obligations"), "2");
  EXPECT_EQ((*Trusted)[0].getAsObject()->getString("credit"), "4000");
  EXPECT_EQ((*Trusted)[2].getAsObject()->getString("check"), "callee-unknown");

  std::string Text;
  llvm::raw_string_ostream OS(Text);
  printText(OS, Rep);
  EXPECT_THAT(Text, HasSubstr("Trusted annotations\n"
                              "  noescape ext at ext.h:2:6: unchecked "
                              "(outside the link unit), 4.000 points (2 "
                              "obligations)\n"
                              "  nonnull ext at ext.h:2:6: unchecked "
                              "(outside the link unit), 1.000 points (1 "
                              "obligation)\n"
                              "  noescape S::fp at s.h:7:6: unchecked "
                              "(callee unknown), 2.000 points (1 "
                              "obligation)\n"));
}

TEST_F(UnsafetyScoreReportFixture, PartiallyOpenApi) {
  EXPECT_EQ(report("version: 1\n").OpenApi, "closed");
  EXPECT_EQ(report("version: 1\nopen_api: { all: true }\n").OpenApi, "open");
  EXPECT_EQ(report("version: 1\nopen_api: { paths: [ 'api/*' ] }\n").OpenApi,
            "partial");
}

TEST_F(UnsafetyScoreReportFixture, ExpectationsOfOtherLinkUnits) {
  EntityId F = entity("f");
  body("/p/src/a.cpp", Null, {F});
  Expectations = "b.cpp\n";
  // No file of this link unit is listed: the prefix may be wrong, unless
  // the expectations file is optional (that of another link unit).
  llvm::Expected<UnsafetyScoreReport> Wrong = tryReport(R"(
version: 1
root: /p
conditional:
  - family: webkit-checked
    expectations: [ { file: expectations, prefix: WebKit/ } ]
)");
  EXPECT_THAT_EXPECTED(Wrong, llvm::FailedWithMessage(
                                  testing::HasSubstr("is its prefix right?")));
  UnsafetyScoreReport Rep = report(R"(
version: 1
root: /p
conditional:
  - family: webkit-checked
    expectations: [ { file: expectations, prefix: WebKit/, optional: true } ]
)");
  EXPECT_TRUE(warns(Rep, "optional expectations file"));
}

TEST_F(UnsafetyScoreReportFixture, BaselineConfigurationMustMatch) {
  EntityId Use = entity("use");
  body("/p/a.cpp", Null, {Use});
  UnsafetyScoreReport BaseReport = report("version: 1\n");
  llvm::json::Value Baseline = toJSON(BaseReport);
  UnsafetyScoreReport Rescored =
      report("version: 1\nweights: { default: 3000 }\n");
  UnsafetyScoreReport Rep = report("version: 1\n");
  ASSERT_THAT_ERROR(compareWithBaseline(Rep, Baseline, &Rescored),
                    llvm::Succeeded());
  EXPECT_FALSE(Rep.Compared->Exact);
  EXPECT_TRUE(warns(Rep, "the change is estimated"));
}

//===----------------------------------------------------------------------===//
// Heat map
//===----------------------------------------------------------------------===//

class UnsafetyScoreHeatMapFixture : public UnsafetyScoreReportFixture {
protected:
  /// Sets where \p C is.
  static ChargedObligation &at(ChargedObligation &C, unsigned Line,
                               uint64_t Expansion = 0) {
    C.At.Line = Line;
    C.At.Expansion = Expansion;
    return C;
  }

  ChargeSource source(llvm::StringRef File, unsigned Line,
                      ExportCounts::Slot Slot, EntityId Function,
                      uint64_t Count) {
    return {{file(File), Line, 1, 0, 0}, Slot, Function, Count};
  }

  unsigned sources(std::vector<ChargeSource> Set) {
    R.Sources.push_back(std::move(Set));
    return R.Sources.size() - 1;
  }

  /// \returns the cell of \p File at \p Line in the view \p V of \p H.
  static HeatCell line(const UnsafetyScoreHeatMap &H,
                       UnsafetyScoreHeatMap::View V, llvm::StringRef File,
                       unsigned Line) {
    auto It = H.Views[V].Lines.find({File.str(), Line});
    return It == H.Views[V].Lines.end() ? HeatCell() : It->second;
  }

  static HeatCell function(const UnsafetyScoreHeatMap &H,
                           UnsafetyScoreHeatMap::View V, llvm::StringRef File,
                           llvm::StringRef Function) {
    auto It = H.Views[V].Functions.find({File.str(), Function.str()});
    return It == H.Views[V].Functions.end() ? HeatCell() : It->second;
  }

  static constexpr auto Paid = UnsafetyScoreHeatMap::Paid;
  static constexpr auto ComesFrom = UnsafetyScoreHeatMap::ComesFrom;
  static constexpr llvm::StringLiteral Config = R"(
version: 1
root: /p
weights:
  categories: { lifetime: 2000, cast: 500 }
exclude: [ "ThirdParty/**" ]
)";
};

TEST_F(UnsafetyScoreHeatMapFixture, ViewsOfAForwardingChain) {
  // deref(p) { *p; *p; } in util.h; twice(p) { (T *)p; deref(p) + deref(p); }
  // use() { twice(unknown()); } in a.cpp.
  EntityId Deref = entity("deref", "/p/util.h");
  EntityId Twice = entity("twice", "/p/util.h");
  EntityId Use = entity("use");
  at(body("/p/util.h", Null, {Deref}), 5);
  ExportCounts Row, OwnRow;
  Row[ExportCounts::LifetimeArgument] = 4;
  Row[ExportCounts::CastArgument] = 1;
  OwnRow[ExportCounts::CastArgument] = 1;
  ChargedObligation &Call =
      at(charge(ChargeOrigin::Call, "/p/a.cpp", Twice, Row), 10);
  Call.Owners = set({Use});
  Call.Own = row(OwnRow);
  Call.Through = set({Deref});
  Call.Sources = sources(
      {source("/p/util.h", 4, ExportCounts::CastArgument, Twice, 1),
       source("/p/util.h", 5, ExportCounts::LifetimeArgument, Deref, 2),
       source("/p/util.h", 6, ExportCounts::LifetimeArgument, Deref, 2)});
  UnsafetyScoreHeatMap H = heatMap(Config);

  // Paid: where it is charged, weighted as in the score.
  HeatCell AtCall = line(H, Paid, "a.cpp", 10);
  EXPECT_EQ(AtCall.Penalty, 4u * 2000u + 500u);
  EXPECT_EQ(AtCall.Unsafe, 5u);
  EXPECT_EQ(AtCall.Counts["lifetime"], 4u);
  EXPECT_EQ(AtCall.Counts["cast"], 1u);
  EXPECT_EQ(line(H, Paid, "util.h", 5).Penalty, 1000u);
  EXPECT_EQ(H.Views[Paid].Lines.size(), 2u);
  EXPECT_EQ(function(H, Paid, "a.cpp", "use").Penalty, 8500u);
  EXPECT_EQ(function(H, Paid, "util.h", "deref").Penalty, 1000u);

  // Comes-from: each obligation where its source is, in the function that
  // exports it; the body obligation where it is.
  EXPECT_EQ(line(H, ComesFrom, "a.cpp", 10).Penalty, 0u);
  EXPECT_EQ(line(H, ComesFrom, "util.h", 4).Penalty, 500u);
  HeatCell Five = line(H, ComesFrom, "util.h", 5);
  EXPECT_EQ(Five.Penalty, 1000u + 2u * 2000u);
  EXPECT_EQ(Five.Counts["null"], 1u);
  EXPECT_EQ(Five.Counts["lifetime"], 2u);
  EXPECT_EQ(line(H, ComesFrom, "util.h", 6).Penalty, 2u * 2000u);
  EXPECT_EQ(function(H, ComesFrom, "util.h", "deref").Penalty, 9000u);
  EXPECT_EQ(function(H, ComesFrom, "util.h", "twice").Penalty, 500u);
  EXPECT_EQ(function(H, ComesFrom, "a.cpp", "use").Penalty, 0u);
  EXPECT_EQ(H.Unattributed, 0u);

  // Both views add up to the score.
  UnsafetyScoreReport Rep = report(Config);
  for (UnsafetyScoreHeatMap::View V : {Paid, ComesFrom}) {
    uint64_t Total = 0;
    for (const auto &[Key, Cell] : H.Views[V].Lines)
      Total += Cell.Penalty;
    EXPECT_EQ(Total, Rep.Total.Penalty);
  }
}

TEST_F(UnsafetyScoreHeatMapFixture, TrustedCalleeCostsWhatItForwardsTo) {
  // As above, but twice also dereferences p itself (line 3), and is trusted:
  // what it exports itself costs nothing; what deref exports still does.
  EntityId Deref = entity("deref", "/p/util.h");
  EntityId Twice = entity("twice", "/p/util.h");
  ExportCounts Row, OwnRow;
  Row[ExportCounts::LifetimeArgument] = 5;
  OwnRow[ExportCounts::LifetimeArgument] = 1;
  ChargedObligation &Call =
      at(charge(ChargeOrigin::Call, "/p/a.cpp", Twice, Row), 10);
  Call.Owners = set({entity("use")});
  Call.Own = row(OwnRow);
  Call.Through = set({Deref});
  Call.Sources = sources(
      {source("/p/util.h", 3, ExportCounts::LifetimeArgument, Twice, 1),
       source("/p/util.h", 5, ExportCounts::LifetimeArgument, Deref, 2),
       source("/p/util.h", 6, ExportCounts::LifetimeArgument, Deref, 2)});
  UnsafetyScoreHeatMap H = heatMap((Config + R"(allowlist:
  - name: twice
    discharges: [ lifetime ]
    justification: Trusted.
    owner: me
)")
                                       .str());
  EXPECT_EQ(line(H, Paid, "a.cpp", 10).Counts["lifetime"], 4u);
  EXPECT_EQ(line(H, ComesFrom, "util.h", 3).Penalty, 0u);
  EXPECT_EQ(line(H, ComesFrom, "util.h", 5).Counts["lifetime"], 2u);
  EXPECT_EQ(line(H, ComesFrom, "util.h", 6).Counts["lifetime"], 2u);
  EXPECT_EQ(H.Unattributed, 0u);
}

TEST_F(UnsafetyScoreHeatMapFixture, WhatCountsWhereItIs) {
  EntityId F = entity("f");
  EntityId G = entity("g", "/p/ThirdParty/z.h");
  // Two expansions of a macro on line 3 add up.
  at(body("/p/a.cpp", Null, {F}), 3, 0x1111);
  at(body("/p/a.cpp", Null, {F}), 3, 0x2222);
  // What does not cost is not shown.
  at(body("/p/a.cpp", Null, {F}, Mechanism::KnownNonNull), 4);
  ExportCounts Lifetime1;
  Lifetime1[ExportCounts::LifetimeArgument] = 1;
  at(charge(ChargeOrigin::ApiFallback, "/p/a.cpp", F, Lifetime1), 5);
  // Excluded files are not shown, nor what comes from them.
  at(body("/p/ThirdParty/z.h", Null, {G}), 6);
  ExportCounts Lifetime3;
  Lifetime3[ExportCounts::LifetimeArgument] = 3;
  ChargedObligation &FromExcluded =
      at(charge(ChargeOrigin::Call, "/p/a.cpp", G, Lifetime3), 7);
  FromExcluded.Owners = set({F});
  FromExcluded.Sources = sources(
      {source("/p/ThirdParty/z.h", 1, ExportCounts::LifetimeArgument, G, 3)});
  // What has no known source is shown where it is charged.
  ChargedObligation &Partly =
      at(charge(ChargeOrigin::Call, "/p/a.cpp", G, Lifetime3), 8);
  Partly.Owners = set({F});
  Partly.Sources =
      sources({source("/p/b.cpp", 2, ExportCounts::LifetimeArgument, F, 1)});
  ChargedObligation &Unknown =
      at(charge(ChargeOrigin::Call, "/p/a.cpp", G, Lifetime1), 9);
  Unknown.Owners = set({F});
  // Indirect calls are where they are, in both views.
  ChargedObligation &Ind = R.Charges.emplace_back();
  Ind.Origin = ChargeOrigin::IndirectCall;
  Ind.At = {file("/p/a.cpp"), 11, 1, 0, 0};
  Ind.Owners = set({F});

  UnsafetyScoreHeatMap H = heatMap(Config);
  for (UnsafetyScoreHeatMap::View V : {Paid, ComesFrom}) {
    HeatCell Macro = line(H, V, "a.cpp", 3);
    EXPECT_EQ(Macro.Counts["null"], 2u);
    EXPECT_EQ(Macro.Penalty, 2000u);
    EXPECT_FALSE(H.Views[V].Lines.count({"a.cpp", 4}));
    EXPECT_FALSE(H.Views[V].Lines.count({"a.cpp", 5}));
    EXPECT_FALSE(H.Views[V].Lines.count({"ThirdParty/z.h", 6}));
    EXPECT_FALSE(H.Views[V].Lines.count({"ThirdParty/z.h", 1}));
    HeatCell Indirect = line(H, V, "a.cpp", 11);
    EXPECT_EQ(Indirect.Counts["indirect-call"], 1u);
    EXPECT_EQ(Indirect.Penalty, 100u);
  }
  EXPECT_EQ(line(H, Paid, "a.cpp", 7).Penalty, 6000u);
  EXPECT_EQ(line(H, ComesFrom, "a.cpp", 7).Penalty, 0u);
  EXPECT_EQ(line(H, Paid, "a.cpp", 8).Penalty, 6000u);
  EXPECT_EQ(line(H, ComesFrom, "b.cpp", 2).Penalty, 2000u);
  EXPECT_EQ(line(H, ComesFrom, "a.cpp", 8).Penalty, 4000u);
  EXPECT_EQ(line(H, ComesFrom, "a.cpp", 9).Penalty, 2000u);
  EXPECT_EQ(H.Unattributed, 4000u + 2000u);
  // What comes from the excluded file is left out, and accounted for: the
  // paid view is the comes-from view and what comes from excluded files.
  EXPECT_EQ(H.ExcludedSources, 6000u);
  uint64_t PaidTotal = 0, FromTotal = 0;
  for (const auto &[Key, Cell] : H.Views[Paid].Lines)
    PaidTotal += Cell.Penalty;
  for (const auto &[Key, Cell] : H.Views[ComesFrom].Lines)
    FromTotal += Cell.Penalty;
  EXPECT_EQ(PaidTotal, FromTotal + H.ExcludedSources);
  EXPECT_EQ(H.Root, "/p");
}

TEST_F(UnsafetyScoreHeatMapFixture, TrustedCalleeBringsItsOtherParameters) {
  // f(p, q) { *p; *q; h(p); f(q, p); } is trusted, h(p) { *p; } is not: a
  // call of f is charged f's own obligation for p, which is trusted, and,
  // through the recursive call, f's for q and h's, which cost. One of f's
  // sources is trusted, not both.
  EntityId F = entity("f", "/p/f.h");
  EntityId Hn = entity("h", "/p/f.h");
  ExportCounts Row, OwnRow;
  Row[ExportCounts::LifetimeArgument] = 3;
  OwnRow[ExportCounts::LifetimeArgument] = 1;
  ChargedObligation &Call =
      at(charge(ChargeOrigin::Call, "/p/a.cpp", F, Row), 10);
  Call.Owners = set({entity("use")});
  Call.Own = row(OwnRow);
  Call.Through = set({F, Hn});
  Call.Sources =
      sources({source("/p/f.h", 1, ExportCounts::LifetimeArgument, F, 1),
               source("/p/f.h", 2, ExportCounts::LifetimeArgument, F, 1),
               source("/p/f.h", 5, ExportCounts::LifetimeArgument, Hn, 1)});
  UnsafetyScoreHeatMap H = heatMap((Config + R"(allowlist:
  - name: f
    discharges: [ lifetime ]
    justification: Trusted.
    owner: me
)")
                                       .str());
  EXPECT_EQ(line(H, Paid, "a.cpp", 10).Counts["lifetime"], 2u);
  EXPECT_EQ(line(H, ComesFrom, "f.h", 1).Penalty, 0u);
  EXPECT_EQ(line(H, ComesFrom, "f.h", 2).Counts["lifetime"], 1u);
  EXPECT_EQ(line(H, ComesFrom, "f.h", 5).Counts["lifetime"], 1u);
  EXPECT_EQ(line(H, ComesFrom, "a.cpp", 10).Penalty, 0u);
  EXPECT_EQ(H.Unattributed, 0u);
}

TEST_F(UnsafetyScoreHeatMapFixture, Formats) {
  UnsafetyScoreHeatMap H;
  auto &Paid = H.Views[UnsafetyScoreHeatMap::Paid];
  Paid.Lines[{"src/a b.cpp", 3}].add("bounds", 2, 3000);
  Paid.Lines[{"src/a b.cpp", 3}].add("null", 1, 1000);
  Paid.Lines[{"src/a b.cpp", 7}].add("lifetime", 1, 250);
  Paid.Lines[{"src/a b.cpp", 0}].add("lifetime", 1, 500);
  Paid.Lines[{"/abs/c.cpp", 1}].add("cast", 10, 10000);
  // A file with only line 0 has no LCOV record.
  Paid.Lines[{"src/zero.cpp", 0}].add("lifetime", 1, 500);
  H.Root = "/p q";
  Paid.Functions[{"src/a b.cpp", "f"}].add("bounds", 2, 3000);
  Paid.Functions[{"src/a b.cpp", "g"}].add("lifetime", 1, 250);
  Paid.Functions[{"/abs/c.cpp", "h"}].add("cast", 10, 10000);

  // LCOV: points rounded up, line 0 left out, files sorted.
  std::string LCOV;
  llvm::raw_string_ostream OS(LCOV);
  writeLCOV(OS, H, UnsafetyScoreHeatMap::Paid);
  EXPECT_EQ(LCOV, "TN:paid\n"
                  "SF:/abs/c.cpp\nDA:1,10\nLF:1\nLH:1\nend_of_record\n"
                  "SF:src/a b.cpp\nDA:3,4\nDA:7,1\nLF:2\nLH:2\n"
                  "end_of_record\n");
  LCOV.clear();
  writeLCOV(OS, H, UnsafetyScoreHeatMap::ComesFrom);
  EXPECT_EQ(LCOV, "TN:comes_from\n");

  // SARIF: the rule of the category that costs the most, the level by
  // penalty, relative URIs from %SRCROOT%.
  llvm::json::Value SARIF = heatMapToSARIF(H);
  const llvm::json::Object *Doc = SARIF.getAsObject();
  ASSERT_TRUE(Doc);
  EXPECT_EQ(Doc->getString("version"), "2.1.0");
  const llvm::json::Array *Runs = Doc->getArray("runs");
  ASSERT_TRUE(Runs);
  ASSERT_EQ(Runs->size(), 2u);
  // %SRCROOT% is the root, as a URI.
  const llvm::json::Object *Bases =
      (*Runs)[0].getAsObject()->getObject("originalUriBaseIds");
  ASSERT_TRUE(Bases);
  EXPECT_EQ(Bases->getObject("%SRCROOT%")->getString("uri"), "file:///p%20q/");
  const llvm::json::Array *Results =
      (*Runs)[0].getAsObject()->getArray("results");
  ASSERT_TRUE(Results);
  ASSERT_EQ(Results->size(), 5u);
  auto Get = [&](size_t I, llvm::StringRef Key) {
    return (*Results)[I].getAsObject()->getString(Key).value_or("");
  };
  EXPECT_EQ(Get(0, "ruleId"), "unsafety/cast");
  EXPECT_EQ(Get(0, "level"), "error");
  // Sorted by file then line: line 0, then 3, then 7.
  EXPECT_EQ(Get(2, "ruleId"), "unsafety/bounds");
  EXPECT_EQ(Get(2, "level"), "warning");
  EXPECT_EQ(Get(3, "level"), "note");
  const llvm::json::Object *Message =
      (*Results)[2].getAsObject()->getObject("message");
  EXPECT_EQ(Message->getString("text"),
            "4.000 points of unsafety charged here: null x1, bounds x2");
  auto Location = [&](size_t I) {
    return (*(*Results)[I].getAsObject()->getArray("locations"))[0]
        .getAsObject()
        ->getObject("physicalLocation");
  };
  EXPECT_EQ(Location(0)->getObject("artifactLocation")->getString("uri"),
            "file:///abs/c.cpp");
  EXPECT_EQ(Location(2)->getObject("artifactLocation")->getString("uri"),
            "src/a%20b.cpp");
  EXPECT_EQ(Location(2)->getObject("artifactLocation")->getString("uriBaseId"),
            "%SRCROOT%");
  EXPECT_EQ(Location(2)->getObject("region")->getInteger("startLine"), 3);
  // Line 0 has no region.
  EXPECT_FALSE(Location(1)->getObject("region"));

  // Treemap: directories, files, functions; each the sum of what is under.
  llvm::json::Value Tree = heatMapToTreemap(H);
  const llvm::json::Object *Root = Tree.getAsObject()->getObject("root");
  ASSERT_TRUE(Root);
  EXPECT_EQ(Root->getObject("paid")->getInteger("penalty"), 13250);
  EXPECT_EQ(Root->getObject("comes-from")->getInteger("penalty"), 0);
  const llvm::json::Array *Top = Root->getArray("children");
  ASSERT_EQ(Top->size(), 2u);
  const llvm::json::Object *Abs = (*Top)[0].getAsObject();
  EXPECT_EQ(Abs->getString("name"), "/");
  EXPECT_EQ(Abs->getString("path"), "/");
  EXPECT_EQ(Abs->getString("kind"), "directory");
  const llvm::json::Object *AbsDir =
      (*Abs->getArray("children"))[0].getAsObject();
  EXPECT_EQ(AbsDir->getString("name"), "abs");
  EXPECT_EQ(AbsDir->getString("path"), "/abs");
  EXPECT_EQ((*AbsDir->getArray("children"))[0].getAsObject()->getString("path"),
            "/abs/c.cpp");
  EXPECT_EQ(Tree.getAsObject()->getInteger("excluded_sources"), 0);
  const llvm::json::Object *Src = (*Top)[1].getAsObject();
  EXPECT_EQ(Src->getString("path"), "src");
  const llvm::json::Object *File =
      (*Src->getArray("children"))[0].getAsObject();
  EXPECT_EQ(File->getString("kind"), "file");
  EXPECT_EQ(File->getString("path"), "src/a b.cpp");
  EXPECT_EQ(File->getObject("paid")->getInteger("penalty"), 3250);
  const llvm::json::Array *Functions = File->getArray("children");
  ASSERT_EQ(Functions->size(), 2u);
  const llvm::json::Object *Fn = (*Functions)[0].getAsObject();
  EXPECT_EQ(Fn->getString("kind"), "function");
  EXPECT_EQ(Fn->getString("name"), "f");
  EXPECT_FALSE(Fn->getArray("children"));
  EXPECT_EQ(Fn->getObject("paid")->getObject("counts")->getInteger("bounds"),
            2);
}

} // namespace
