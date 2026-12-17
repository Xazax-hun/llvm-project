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
using ::testing::Not;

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
  EXPECT_EQ(C->SectionTexts.size(), 7u);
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
  EXPECT_NE(A->SectionTexts["exclude"], B->SectionTexts["exclude"]);
  EXPECT_EQ(A->SectionTexts["allowlist"], B->SectionTexts["allowlist"]);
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
  EXPECT_EQ(One->SectionTexts, Two->SectionTexts);
}

TEST_F(UnsafetyScoreConfigTest, RejectsInvalidConfigurations) {
  EXPECT_THAT(error("version: 2\n"), HasSubstr("unsupported version 2"));
  EXPECT_THAT(error("weights: {}\n"), HasSubstr("missing required key"));
  EXPECT_THAT(error("version: 1\nfoo: 1\n"), HasSubstr("unknown key 'foo'"));
  // The weight of the levels of an indirect call's arguments is gone.
  EXPECT_THAT(
      error("version: 1\nweights: { indirect_call: { per_level: 500 } }\n"),
      HasSubstr("unknown key 'per_level'"));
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
    R.Entities.push_back({Id, file(File), Internal});
    EntityNames[Id] = Name.str();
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
    std::vector<std::string> Names;
    for (const ChargedEntity &E : R.Entities)
      Names.push_back(EntityNames.count(E.Id) ? EntityNames.at(E.Id) : "");
    return computeUnsafetyScoreReport(R, *C, Top, HeatMap, Names);
  }

  /// How many files and functions reports rank, all if 0.
  unsigned Top = 0;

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
  /// The names reports give the entities, as nameEntitiesFromUSRs would.
  std::map<EntityId, std::string> EntityNames;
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
  // Null 1000 + Bounds 1500 + the indirect call.
  EXPECT_EQ(Rep.Total.Penalty, 2600u);
  EXPECT_EQ(Rep.Total.Obligations, 4u);
  EXPECT_EQ(Rep.Total.Unsafe, 2u);
  EXPECT_EQ(Rep.Total.Indirect.Calls, 1u);
  EXPECT_EQ(Rep.Total.Indirect.Penalty, 100u);
  EXPECT_EQ(cell(Rep.Total, "null", "discharged:known-non-null").Credit, 1000u);
  EXPECT_EQ(cell(Rep.Total, "null", "trapped:sanitizer").Penalty, 0u);
  ASSERT_EQ(Rep.TopFunctions.size(), 1u);
  EXPECT_EQ(Rep.TopFunctions[0].Name, "f");
  EXPECT_EQ(Rep.TopFunctions[0].Penalty, 2600u);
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
    body(File, Lifetime, {F}).Conditional = {{Mechanism::WebKitRefCounted},
                                             {Mechanism::WebKitChecked}};
    body(File, Lifetime, {F});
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
  // In force in in.cpp only: one discharged, one unsafe; the other files are
  // charged both.
  EXPECT_EQ(
      cell(Rep.Total, "lifetime", "discharged:webkit-ref-counted").Obligations,
      1u);
  EXPECT_EQ(Rep.Total.Penalty, 5000u);
  EXPECT_EQ(Rep.Total.Counterfactuals["webkit-ref-counted"].Obligations, 2u);
  EXPECT_EQ(Rep.Total.Counterfactuals["webkit-checked"].Obligations, 2u);
  // The pattern that matches no file.
  EXPECT_TRUE(warns(Rep, "'excluded_files' pattern 'nothing/*'"));
  EXPECT_FALSE(warns(Rep, "'excluded/Glob*'"));
}

TEST_F(UnsafetyScoreReportFixture, DischargingMechanismWinsOverTrapping) {
  EntityId F = entity("f");
  // Whatever the order they are listed in.
  body("/p/a.cpp", Lifetime, {F}).Conditional = {{Mechanism::WebKitChecked},
                                                 {Mechanism::WebKitRefCounted}};
  UnsafetyScoreReport Rep = report(R"(
version: 1
conditional:
  - family: webkit-checked
  - family: webkit-ref-counted
)");
  EXPECT_EQ(
      cell(Rep.Total, "lifetime", "discharged:webkit-ref-counted").Obligations,
      1u);
  EXPECT_EQ(Rep.Total.Penalty, 0u);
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
  Row[ExportCounts::Cast] = 2;
  Row[ExportCounts::Union] = 1;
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
  Row[ExportCounts::Cast] = 1;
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

TEST_F(UnsafetyScoreReportFixture, FallbacksAreOwnedByTheirFunctions) {
  // The fallback of a template is charged once, owned by its
  // specializations, without a callee: they decide whether the API is open,
  // whether it is allowlisted and where it is attributed.
  EntityId Int = entity("WebKit::WKPageLoad", "/p/src/a.cpp");
  EntityId Long = entity("WebKit::WKPageLoad", "/p/src/b.cpp");
  EntityId Helper = entity("helper", "/p/src/a.cpp");
  ExportCounts Row;
  Row[ExportCounts::Cast] = 1;
  for (std::vector<EntityId> Owners :
       {std::vector<EntityId>{Int, Long}, std::vector<EntityId>{Int, Helper}}) {
    ChargedObligation &C =
        charge(ChargeOrigin::ApiFallback, "/p/src/a.cpp", Int, Row);
    C.Callee.reset();
    C.Owners = set(Owners);
  }
  UnsafetyScoreReport Rep = report(R"(
version: 1
open_api: { functions: [ "WebKit::WK*" ] }
)");
  // The second is not opened: helper is not WebKit's.
  EXPECT_EQ(Rep.Total.Penalty, 1000u);
  EXPECT_EQ(cell(Rep.Total, "cast", "not-counted").Obligations, 1u);
  ASSERT_FALSE(Rep.TopFunctions.empty());
  EXPECT_EQ(Rep.TopFunctions[0].Name, "WebKit::WKPageLoad");
  Rep = report(R"(
version: 1
open_api: { all: true }
allowlist:
  - name: WebKit::WKPageLoad
    discharges: [ cast ]
    justification: Trusted.
    owner: me
)");
  EXPECT_EQ(Rep.Total.Penalty, 1000u);
  EXPECT_EQ(cell(Rep.Total, "cast", "allowlisted").Obligations, 1u);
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
  EntityId Leak = entity("WebCore::leak");
  EntityId Use = entity("use");
  ExportCounts Row;
  Row[ExportCounts::Cast] = 2;
  Row[ExportCounts::LifetimeArgument] = 1;
  // A trusted callee covers all its call charges, what it forwards to
  // other functions included.
  ChargedObligation &Trusted =
      charge(ChargeOrigin::Call, "/p/a.cpp", Ctor, Row);
  Trusted.Owners = set({Use});
  charge(ChargeOrigin::BodyFallback, "/p/RefPtr.h", Ctor, Row);
  // An untrusted callee covers nothing.
  ChargedObligation &Untrusted =
      charge(ChargeOrigin::Call, "/p/a.cpp", Leak, Row);
  Untrusted.Owners = set({Use});
  UnsafetyScoreReport Rep = report(R"(
version: 1
allowlist:
  - name: WTF
    discharges: [ cast, lifetime ]
    justification: Trusted.
    owner: me
)");
  EXPECT_EQ(Rep.Allowlist[0].Obligations, 3u + 3u);
  EXPECT_EQ(Rep.Total.Penalty, 3u * 1000u);
  EXPECT_EQ(cell(Rep.Total, "lifetime", "unsafe").Obligations, 1u);
  EXPECT_EQ(cell(Rep.Total, "cast", "unsafe").Obligations, 2u);
}

TEST_F(UnsafetyScoreReportFixture, AllowlistByRoots) {
  EntityId Down = entity("WTF::dynamicDowncast", "/p/TypeCasts.h");
  EntityId Is = entity("WTF::is", "/p/TypeCasts.h");
  EntityId Raw = entity("WebCore::rawCast");
  EntityId Helper = entity("WebCore::Node::hasTagName");
  EntityId Use = entity("use");
  ExportCounts Row;
  Row[ExportCounts::Cast] = 1;
  Row[ExportCounts::Bounds] = 1;
  // The cast of a call of a helper comes from trusted functions only:
  // allowlisted, whoever the callee is; its bounds have no known roots.
  ChargedObligation &Trusted =
      charge(ChargeOrigin::Call, "/p/a.cpp", Helper, Row);
  Trusted.Owners = set({Use});
  Trusted.Roots[1] = set({Down, Is});
  // A fallback likewise.
  ChargedObligation &Fallback =
      charge(ChargeOrigin::BodyFallback, "/p/a.cpp", Helper, Row);
  Fallback.Roots[1] = set({Down});
  // One root not trusted: charged.
  ChargedObligation &Mixed =
      charge(ChargeOrigin::Call, "/p/a.cpp", Helper, Row);
  Mixed.Owners = set({Use});
  Mixed.Roots[1] = set({Down, Raw});
  UnsafetyScoreReport Rep = report(R"(
version: 1
allowlist:
  - name: WTF::dynamicDowncast
    discharges: [ cast ]
    justification: Checks the type.
    owner: me
  - name: WTF::is
    discharges: [ cast, null ]
    justification: Checks the type.
    owner: me
)");
  // Credited to the entry of the first root.
  EXPECT_EQ(Rep.Allowlist[0].Obligations, 2u);
  EXPECT_EQ(Rep.Allowlist[1].Obligations, 0u);
  EXPECT_EQ(cell(Rep.Total, "cast", "unsafe").Obligations, 1u);
  EXPECT_EQ(cell(Rep.Total, "bounds", "unsafe").Obligations, 3u);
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

  // Same configuration, more code.
  body("/p/a.cpp", Null, {Use});
  UnsafetyScoreReport Rep = report(Base);
  Rep.LinkUnit = "lu";
  ASSERT_THAT_ERROR(compareWithBaseline(Rep, Baseline), llvm::Succeeded());
  ASSERT_TRUE(Rep.Compared);
  EXPECT_FALSE(Rep.Compared->ConfigChanged);
  EXPECT_TRUE(Rep.Compared->ChangedSections.empty());
  EXPECT_EQ(Rep.Compared->Penalty.delta(), 1000);
  EXPECT_EQ(Rep.Compared->Categories["null"].delta(), 1000);
  EXPECT_EQ(Rep.Compared->Files["/p/a.cpp"].delta(), 1000);
  EXPECT_EQ(Rep.Compared->Files["/p/RefPtr.h"].delta(), 0);
  EXPECT_EQ(Rep.Compared->Functions["use"].delta(), 1000);
  EXPECT_FALSE(warns(Rep, "link unit"));

  // An allowlist entry: the section that changed is listed.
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
  // By entry.
  EXPECT_EQ(Rep.Compared->Allowlist["WTF::RefPtr"].delta(), 1000);
  // What a report no longer ranks, of all that cost, costs 0 there.
  EXPECT_EQ(Rep.Compared->Functions["WTF::RefPtr::get"].delta(), -1000);
  // Another link unit.
  EXPECT_TRUE(warns(Rep, "the baseline is a report of link unit 'lu'"));

  // Weights.
  Rep = report("version: 1\nweights: { categories: { lifetime: 5000 } }\n");
  ASSERT_THAT_ERROR(compareWithBaseline(Rep, Baseline), llvm::Succeeded());
  EXPECT_EQ(Rep.Compared->ChangedSections, std::vector<std::string>{"weights"});
  EXPECT_EQ(Rep.Compared->Penalty.delta(), 5000);

  // Exclusions.
  Rep = report("version: 1\nroot: /p\nexclude: [ RefPtr.h ]\n");
  ASSERT_THAT_ERROR(compareWithBaseline(Rep, Baseline), llvm::Succeeded());
  EXPECT_EQ(Rep.Compared->ExcludedPenalty.delta(), 1000);
  EXPECT_EQ(Rep.Compared->ChangedSections,
            (std::vector<std::string>{"exclude", "root"}));

  EXPECT_THAT_ERROR(compareWithBaseline(Rep, llvm::json::Object{}),
                    llvm::Failed());
}

TEST_F(UnsafetyScoreReportFixture, ComparesListsCutOffByTop) {
  // b costs the most, then a; with one ranked, a is cut off the baseline.
  body("/p/a.cpp", Null, {entity("a")});
  body("/p/b.cpp", Null, {entity("b")});
  body("/p/b.cpp", Null, {entity("b")});
  Top = 1;
  UnsafetyScoreReport BaseReport = report("version: 1\n");
  EXPECT_TRUE(BaseReport.TopFilesTruncated);
  EXPECT_TRUE(BaseReport.TopFunctionsTruncated);
  llvm::json::Value Baseline = toJSON(BaseReport);
  EXPECT_EQ(Baseline.getAsObject()->getBoolean("top_files_truncated"), true);

  // a now costs the most: it is ranked, b is cut off. Neither has a known
  // amount on both sides, so neither is compared.
  body("/p/a.cpp", Null, {entity("a")});
  body("/p/a.cpp", Null, {entity("a")});
  UnsafetyScoreReport Rep = report("version: 1\n");
  ASSERT_THAT_ERROR(compareWithBaseline(Rep, Baseline), llvm::Succeeded());
  EXPECT_TRUE(Rep.Compared->Files.empty());
  EXPECT_TRUE(Rep.Compared->Functions.empty());

  // Ranking all: a, cut off the baseline, is still not compared; b, ranked
  // in both, is.
  Top = 0;
  Rep = report("version: 1\n");
  EXPECT_FALSE(Rep.TopFilesTruncated);
  ASSERT_THAT_ERROR(compareWithBaseline(Rep, Baseline), llvm::Succeeded());
  EXPECT_EQ(Rep.Compared->Functions.size(), 1u);
  EXPECT_EQ(Rep.Compared->Functions["b"].delta(), 0);
}

TEST_F(UnsafetyScoreReportFixture, ComparesWithABaselineOfAnOlderAnalysis) {
  EntityId Use = entity("use");
  body("/p/a.cpp", Null, {Use});
  llvm::StringRef Config = "version: 1\n";
  UnsafetyScoreReport BaseReport = report(Config);
  llvm::json::Value Baseline = toJSON(BaseReport);
  llvm::json::Object &Root = *Baseline.getAsObject();
  Root["analysis_version"] = 17;

  body("/p/a.cpp", Null, {Use});
  UnsafetyScoreReport Rep = report(Config);
  ASSERT_THAT_ERROR(compareWithBaseline(Rep, Baseline), llvm::Succeeded());
  EXPECT_EQ(Rep.Compared->BaselineAnalysisVersion, 17u);
  EXPECT_TRUE(warns(Rep, "the baseline is a report of version 17 of the "
                         "analysis"));
  std::string Text;
  llvm::raw_string_ostream OS(Text);
  printText(OS, Rep);
  EXPECT_NE(Text.find("the analysis changed (version 17 -> " +
                      std::to_string(UnsafetyScoreAnalysisVersion) + ")"),
            std::string::npos);
  // A baseline must say which version of the analysis made it.
  Root.erase("analysis_version");
  EXPECT_THAT_ERROR(compareWithBaseline(Rep, Baseline), llvm::Failed());
  Root["analysis_version"] = -1;
  EXPECT_THAT_ERROR(compareWithBaseline(Rep, Baseline), llvm::Failed());
}

TEST_F(UnsafetyScoreReportFixture, ComparesTheExtractionConfigurations) {
  body("/p/a.cpp", Null, {entity("use")});
  llvm::StringRef Config = "version: 1\n";
  R.SystemRoots = {{{}, 1}};
  R.ExtractionConfigs = {{"cfg", 1}};
  llvm::json::Value Baseline = toJSON(report(Config));
  auto Changed = [&] {
    UnsafetyScoreReport Rep = report(Config);
    EXPECT_THAT_ERROR(compareWithBaseline(Rep, Baseline), llvm::Succeeded());
    return Rep.Compared->ExtractionConfigChanged;
  };
  // More translation units with the same configuration.
  R.SystemRoots = {{{}, 2}};
  R.ExtractionConfigs = {{"cfg", 2}};
  EXPECT_FALSE(Changed());
  // One without any.
  R.ExtractionConfigs = {{"cfg", 1}};
  EXPECT_TRUE(Changed());
  // Another configuration.
  R.ExtractionConfigs = {{"other", 2}};
  EXPECT_TRUE(Changed());
}

TEST_F(UnsafetyScoreReportFixture, ShowsTheSystemRoots) {
  body("/p/a.cpp", Null, {entity("use")});
  llvm::StringRef Config = "version: 1\nroot: /p\n";
  SystemRoot SDK{"/sdk", SystemRootKind::Sysroot};
  SystemRoot LibCxx{"/tc/include/c++/v1", SystemRootKind::ToolchainLibcxx};
  SystemRoot Given{"/p/third", SystemRootKind::Given};
  R.SystemRoots = {{{SDK, LibCxx, Given}, 2}};
  UnsafetyScoreReport One = report(Config);
  EXPECT_EQ(One.TranslationUnits, 2u);
  ASSERT_EQ(One.SystemRoots.size(), 1u);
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
          {"roots",
           llvm::json::Array{
               llvm::json::Object{{"path", "/sdk"}, {"kind", "sysroot"}},
               llvm::json::Object{{"path", "/tc/include/c++/v1"},
                                  {"kind", "toolchain-libcxx"}},
               llvm::json::Object{{"path", "/p/third"}, {"kind", "given"}}}}}));

  // The roots must be the same in every translation unit.
  R.SystemRoots = {{{SDK, LibCxx}, 1}, {{SDK, LibCxx, Given}, 1}};
  UnsafetyScoreReport Same = report(Config);
  EXPECT_TRUE(warns(Same, "2 different sets of system roots"));
}

TEST_F(UnsafetyScoreReportFixture, ShowsReportedUsesApart) {
  // The Lifetime obligations of uses the lifetime safety analysis reports,
  // dangling or invalidated, unsafe or discharged (a use of an object the
  // collector keeps alive), are shown apart under their outcome.
  EntityId F = entity("f");
  body("/p/a.cpp", Lifetime, {F}).Reported = ReportedUse::Dangling;
  body("/p/a.cpp", Lifetime, {F}).Reported = ReportedUse::Invalidated;
  body("/p/a.cpp", Lifetime, {F}).Reported = ReportedUse::Invalidated;
  ChargedObligation &Collected =
      body("/p/a.cpp", Lifetime, {F}, Mechanism::GcManaged);
  Collected.Reported = ReportedUse::Invalidated;
  body("/p/a.cpp", Lifetime, {F});
  body("/p/a.cpp", Null, {F});
  UnsafetyScoreReport Rep = report("version: 1\n");
  EXPECT_EQ(cell(Rep.Total, "lifetime", "unsafe").Obligations, 4u);
  EXPECT_EQ(Rep.Total.ReportedUses["unsafe"]["dangling"], 1u);
  EXPECT_EQ(Rep.Total.ReportedUses["unsafe"]["invalidated"], 2u);
  EXPECT_EQ(Rep.Total.ReportedUses["discharged:gc-managed"]["invalidated"], 1u);
  std::string Text;
  llvm::raw_string_ostream OS(Text);
  printText(OS, Rep);
  EXPECT_NE(Text.find("      unsafe                                  4\n"
                      "        of which reported dangling 1, reported "
                      "invalidated 2\n"),
            std::string::npos)
      << Text;
  EXPECT_NE(Text.find("credit 1.000\n        of which reported invalidated "
                      "1\n"),
            std::string::npos)
      << Text;
  // Null has none.
  EXPECT_EQ(Text.find("of which", Text.find("null")), std::string::npos);
  llvm::json::Value V = toJSON(Rep);
  const llvm::json::Object *Unsafe = V.getAsObject()
                                         ->getObject("total")
                                         ->getObject("matrix")
                                         ->getObject("lifetime")
                                         ->getObject("unsafe");
  ASSERT_TRUE(Unsafe);
  EXPECT_EQ(*Unsafe->get("reported"),
            llvm::json::Value(
                llvm::json::Object{{"dangling", "1"}, {"invalidated", "2"}}));
}

TEST_F(UnsafetyScoreReportFixture, NotesTranslationUnitsWithWrapv) {
  body("/p/a.cpp", Null, {entity("use")});
  R.SystemRoots = {{{}, 5}};
  auto TextOf = [](const UnsafetyScoreReport &Rep) {
    std::string Text;
    llvm::raw_string_ostream OS(Text);
    printText(OS, Rep);
    return Text;
  };
  // Nothing is noted when no translation unit defines signed overflow.
  UnsafetyScoreReport None = report("version: 1\n");
  EXPECT_EQ(TextOf(None).find("-fwrapv"), std::string::npos);
  EXPECT_FALSE(toJSON(None).getAsObject()->get("wrapv_translation_units"));
  R.SignedOverflowDefined = 2;
  UnsafetyScoreReport Two = report("version: 1\n");
  EXPECT_EQ(Two.SignedOverflowDefined, 2u);
  EXPECT_NE(TextOf(Two).find("  -fwrapv: signed overflow is defined in 2 of 5 "
                             "translation units (wrapping arithmetic is not "
                             "charged)\n"),
            std::string::npos);
  EXPECT_EQ(toJSON(Two).getAsObject()->getInteger("wrapv_translation_units"),
            2);
}

TEST_F(UnsafetyScoreReportFixture, NotesTranslationUnitsWithoutStrictAliasing) {
  body("/p/a.cpp", Null, {entity("use")});
  R.SystemRoots = {{{}, 5}};
  auto TextOf = [](const UnsafetyScoreReport &Rep) {
    std::string Text;
    llvm::raw_string_ostream OS(Text);
    printText(OS, Rep);
    return Text;
  };
  UnsafetyScoreReport None = report("version: 1\n");
  EXPECT_EQ(TextOf(None).find("-fno-strict-aliasing"), std::string::npos);
  EXPECT_FALSE(
      toJSON(None).getAsObject()->get("no_strict_aliasing_translation_units"));
  R.RelaxedAliasing = 3;
  UnsafetyScoreReport Three = report("version: 1\n");
  EXPECT_EQ(Three.RelaxedAliasing, 3u);
  EXPECT_NE(TextOf(Three).find(
                "  -fno-strict-aliasing: the aliasing rules are dropped in 3 "
                "of 5 translation units (pointer casts between integer types "
                "of the same representation are not charged)\n"),
            std::string::npos);
  EXPECT_EQ(toJSON(Three).getAsObject()->getInteger(
                "no_strict_aliasing_translation_units"),
            3);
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

TEST_F(UnsafetyScoreReportFixture, ListsOwnerInvariantsPerClass) {
  // Two specializations of one class template, and another class.
  auto Class = [&](llvm::StringRef Name, llvm::StringRef USR, unsigned Line) {
    EntityId Id = Table.getId(EntityName(("c:" + USR).str(), "", {}));
    unsigned F = file("/p/Vector.h");
    R.Entities.push_back({Id, F, false, DeclarationLocation{F, Line, 8, 0}});
    EntityNames[Id] = Name.str();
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

TEST_F(UnsafetyScoreReportFixture, BoundaryWarningCountsWhatIsNotExcluded) {
  for (unsigned I = 0; I < 8; ++I)
    body("/p/a.cpp", Null, {entity("f" + std::to_string(I))});
  auto Boundary = [&](llvm::StringRef Name, llvm::StringRef File) {
    CheckedAnnotation A{AnnotationKind::Boundary, 0, true, "b*"};
    R.Annotations.push_back({entity(Name, File), {file(File), 1, 1, 0}, A});
  };
  // One of 9 functions, the excluded ones apart.
  Boundary("b", "/p/a.cpp");
  for (llvm::StringRef Name : {"b1", "b2", "b3"})
    Boundary(Name, "/p/ext/x.cpp");
  UnsafetyScoreReport Rep =
      report("version: 1\nroot: /p\nexclude: [ \"ext/**\" ]\n");
  EXPECT_TRUE(warns(Rep, "matches 1 of the 9 functions"));
}

TEST_F(UnsafetyScoreReportFixture, ListsTrustedAndUntrustedAnnotations) {
  auto Annotate = [&](EntityId Fn, llvm::StringRef File, unsigned Line,
                      unsigned Param, llvm::StringRef Untrusted = "") {
    CheckedAnnotation A{AnnotationKind::NoEscape, Param, Untrusted.empty(),
                        Untrusted.str()};
    R.Annotations.push_back({Fn, {file(File), Line, 12, 0}, A});
  };
  EntityId Keep = entity("keep");
  EntityId Store = entity("store");
  EntityId Lib = entity("lib", "/p/third_party/x.cpp");
  Annotate(Keep, "/p/a.cpp", 3, 0);
  Annotate(Store, "/p/a.cpp", 5, 1, "fired");
  Annotate(Store, "/p/a.cpp", 5, 2, "disabled");
  // What excluded files have is not listed.
  Annotate(Lib, "/p/third_party/x.cpp", 1, 0, "fired");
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

TEST_F(UnsafetyScoreReportFixture, ListsLifetimeBoundAnnotations) {
  auto Annotate = [&](EntityId Fn, unsigned Line, unsigned Param) {
    R.Annotations.push_back({Fn,
                             {file("/p/a.cpp"), Line, 12, 0},
                             {AnnotationKind::LifetimeBound, Param}});
  };
  // Trusted unchecked, wherever the function is.
  EntityId Pick = entity("pick");
  EntityId Get = entity("S::get");
  Annotate(Pick, 3, 0);
  Annotate(Get, 5, ImplicitObjectParam);
  UnsafetyScoreReport Rep = report("version: 1\nroot: /p\n");
  ASSERT_EQ(Rep.Annotations.size(), 2u);
  EXPECT_EQ(Rep.Annotations[0].Kind, "lifetimebound");
  EXPECT_EQ(Rep.Annotations[0].Name, "pick");
  EXPECT_EQ(Rep.Annotations[0].Param, 0u);
  EXPECT_TRUE(Rep.Annotations[0].Trusted);
  EXPECT_EQ(Rep.Annotations[1].Name, "S::get");
  EXPECT_FALSE(Rep.Annotations[1].Param);
  EXPECT_TRUE(Rep.Annotations[1].Trusted);

  llvm::json::Value J = toJSON(Rep);
  EXPECT_FALSE(J.getAsObject()->getObject("credits")->get("lifetimebound"));
  std::string Text;
  llvm::raw_string_ostream OS(Text);
  printText(OS, Rep);
  EXPECT_THAT(Text, HasSubstr("Trusted annotations\n"
                              "  lifetimebound pick param 0 at a.cpp:3:12: "
                              "unchecked\n"
                              "  lifetimebound S::get at a.cpp:5:12: "
                              "unchecked\n"));
  EXPECT_THAT(Text, Not(HasSubstr("Untrusted annotations")));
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
  Trusting("/p/a.cpp", Null, Ext);
  Trusting("/p/a.cpp", Null, Ext);
  Trusting("/p/a.cpp", Escape, Ext);
  Trusting("/p/a.cpp", Null, Fp);
  // What excluded files have is not credited.
  Trusting("/p/third_party/x.cpp", Null, Fp);
  UnsafetyScoreReport Rep = report(R"(
version: 1
root: /p
exclude: [ "third_party/**" ]
weights: { categories: { null: 2000 } }
)");
  EXPECT_EQ(Rep.Total.Penalty, 0u);
  EXPECT_EQ(cell(Rep.Total, "null", "discharged:unchecked-annotation").Credit,
            6000u);
  // Per declaration and kind, by place: `noescape` of a function the call
  // names, then its non-null result.
  ASSERT_EQ(Rep.Annotations.size(), 3u);
  EXPECT_EQ(Rep.Annotations[0].Kind, "noescape");
  EXPECT_EQ(Rep.Annotations[0].Name, "ext");
  EXPECT_EQ(Rep.Annotations[0].Credit, 1000u);
  const UnsafetyScoreReport::Annotation &N = Rep.Annotations[1];
  EXPECT_EQ(N.Kind, "nonnull");
  EXPECT_EQ(N.Name, "ext");
  EXPECT_EQ(N.File, "ext.h");
  EXPECT_EQ(N.Line, 2u);
  EXPECT_FALSE(N.Param);
  EXPECT_TRUE(N.Trusted);
  EXPECT_EQ(N.Check, "outside-link-unit");
  EXPECT_EQ(N.Obligations, 2u);
  EXPECT_EQ(N.Credit, 4000u);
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
  EXPECT_EQ((*Trusted)[1].getAsObject()->getString("obligations"), "2");
  EXPECT_EQ((*Trusted)[1].getAsObject()->getString("credit"), "4000");
  EXPECT_EQ((*Trusted)[2].getAsObject()->getString("check"), "callee-unknown");

  std::string Text;
  llvm::raw_string_ostream OS(Text);
  printText(OS, Rep);
  EXPECT_THAT(Text, HasSubstr("Trusted annotations\n"
                              "  noescape ext at ext.h:2:6: unchecked "
                              "(outside the link unit), 1.000 points (1 "
                              "obligation)\n"
                              "  nonnull ext at ext.h:2:6: unchecked "
                              "(outside the link unit), 4.000 points (2 "
                              "obligations)\n"
                              "  nonnull S::fp at s.h:7:6: unchecked "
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

  /// \returns the cell of \p File at \p Line in \p H.
  static HeatCell line(const UnsafetyScoreHeatMap &H, llvm::StringRef File,
                       unsigned Line) {
    auto It = H.Lines.find({File.str(), Line});
    return It == H.Lines.end() ? HeatCell() : It->second;
  }

  static HeatCell function(const UnsafetyScoreHeatMap &H, llvm::StringRef File,
                           llvm::StringRef Function) {
    auto It = H.Functions.find({File.str(), Function.str()});
    return It == H.Functions.end() ? HeatCell() : It->second;
  }

  static constexpr llvm::StringLiteral Config = R"(
version: 1
root: /p
weights:
  categories: { lifetime: 2000, cast: 500 }
exclude: [ "ThirdParty/**" ]
)";
};

TEST_F(UnsafetyScoreHeatMapFixture, WhereItIsCharged) {
  // deref(p) { *p; *p; } in util.h; twice(p) { (T *)p; deref(p) + deref(p); }
  // use() { twice(unknown()); } in a.cpp.
  EntityId Deref = entity("deref", "/p/util.h");
  EntityId Twice = entity("twice", "/p/util.h");
  EntityId Use = entity("use");
  at(body("/p/util.h", Null, {Deref}), 5);
  ExportCounts Row;
  Row[ExportCounts::LifetimeArgument] = 4;
  Row[ExportCounts::Cast] = 1;
  ChargedObligation &Call =
      at(charge(ChargeOrigin::Call, "/p/a.cpp", Twice, Row), 10);
  Call.Owners = set({Use});
  UnsafetyScoreHeatMap H = heatMap(Config);

  // Where it is charged, weighted as in the score.
  HeatCell AtCall = line(H, "a.cpp", 10);
  EXPECT_EQ(AtCall.Penalty, 4u * 2000u + 500u);
  EXPECT_EQ(AtCall.Unsafe, 5u);
  EXPECT_EQ(AtCall.Counts["lifetime"], 4u);
  EXPECT_EQ(AtCall.Counts["cast"], 1u);
  EXPECT_EQ(line(H, "util.h", 5).Penalty, 1000u);
  EXPECT_EQ(H.Lines.size(), 2u);
  EXPECT_EQ(function(H, "a.cpp", "use").Penalty, 8500u);
  EXPECT_EQ(function(H, "util.h", "deref").Penalty, 1000u);

  // It adds up to the score.
  UnsafetyScoreReport Rep = report(Config);
  uint64_t Total = 0;
  for (const auto &[Key, Cell] : H.Lines)
    Total += Cell.Penalty;
  EXPECT_EQ(Total, Rep.Total.Penalty);
}

TEST_F(UnsafetyScoreHeatMapFixture, TrustedCalleeCostsNothing) {
  // As above, and twice is trusted: what it forwards to deref too.
  EntityId Twice = entity("twice", "/p/util.h");
  ExportCounts Row;
  Row[ExportCounts::LifetimeArgument] = 5;
  ChargedObligation &Call =
      at(charge(ChargeOrigin::Call, "/p/a.cpp", Twice, Row), 10);
  Call.Owners = set({entity("use")});
  UnsafetyScoreHeatMap H = heatMap((Config + R"(allowlist:
  - name: twice
    discharges: [ lifetime ]
    justification: Trusted.
    owner: me
)")
                                       .str());
  EXPECT_TRUE(H.Lines.empty());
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
  // Excluded files are not shown.
  at(body("/p/ThirdParty/z.h", Null, {G}), 6);
  // A call of a function of an excluded file is where it is.
  ExportCounts Lifetime3;
  Lifetime3[ExportCounts::LifetimeArgument] = 3;
  ChargedObligation &ToExcluded =
      at(charge(ChargeOrigin::Call, "/p/a.cpp", G, Lifetime3), 7);
  ToExcluded.Owners = set({F});
  // Indirect calls are where they are.
  ChargedObligation &Ind = R.Charges.emplace_back();
  Ind.Origin = ChargeOrigin::IndirectCall;
  Ind.At = {file("/p/a.cpp"), 11, 1, 0, 0};
  Ind.Owners = set({F});

  UnsafetyScoreHeatMap H = heatMap(Config);
  HeatCell Macro = line(H, "a.cpp", 3);
  EXPECT_EQ(Macro.Counts["null"], 2u);
  EXPECT_EQ(Macro.Penalty, 2000u);
  EXPECT_FALSE(H.Lines.count({"a.cpp", 4}));
  EXPECT_FALSE(H.Lines.count({"a.cpp", 5}));
  EXPECT_FALSE(H.Lines.count({"ThirdParty/z.h", 6}));
  HeatCell Indirect = line(H, "a.cpp", 11);
  EXPECT_EQ(Indirect.Counts["indirect-call"], 1u);
  EXPECT_EQ(Indirect.Penalty, 100u);
  EXPECT_EQ(line(H, "a.cpp", 7).Penalty, 6000u);
  EXPECT_EQ(H.Root, "/p");
}

TEST_F(UnsafetyScoreHeatMapFixture, Formats) {
  UnsafetyScoreHeatMap H;
  H.Lines[{"src/a b.cpp", 3}].add("bounds", 2, 3000);
  H.Lines[{"src/a b.cpp", 3}].add("null", 1, 1000);
  H.Lines[{"src/a b.cpp", 7}].add("lifetime", 1, 250);
  H.Lines[{"src/a b.cpp", 0}].add("lifetime", 1, 500);
  H.Lines[{"/abs/c.cpp", 1}].add("cast", 10, 10000);
  // A file with only line 0 has no LCOV record.
  H.Lines[{"src/zero.cpp", 0}].add("lifetime", 1, 500);
  H.Root = "/p q";
  H.Functions[{"src/a b.cpp", "f"}].add("bounds", 2, 3000);
  H.Functions[{"src/a b.cpp", "g"}].add("lifetime", 1, 250);
  H.Functions[{"/abs/c.cpp", "h"}].add("cast", 10, 10000);

  // LCOV: points rounded up, line 0 left out, files sorted.
  std::string LCOV;
  llvm::raw_string_ostream OS(LCOV);
  writeLCOV(OS, H);
  EXPECT_EQ(LCOV, "TN:paid\n"
                  "SF:/abs/c.cpp\nDA:1,10\nLF:1\nLH:1\nend_of_record\n"
                  "SF:src/a b.cpp\nDA:3,4\nDA:7,1\nLF:2\nLH:2\n"
                  "end_of_record\n");

  // SARIF: the rule of the category that costs the most, the level by
  // penalty, relative URIs from %SRCROOT%.
  llvm::json::Value SARIF = heatMapToSARIF(H);
  const llvm::json::Object *Doc = SARIF.getAsObject();
  ASSERT_TRUE(Doc);
  EXPECT_EQ(Doc->getString("version"), "2.1.0");
  const llvm::json::Array *Runs = Doc->getArray("runs");
  ASSERT_TRUE(Runs);
  ASSERT_EQ(Runs->size(), 1u);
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

TEST(UnsafetyScoreNamesTest, NamesFromUSRs) {
  // Qualified names without template arguments, parameters or the
  // library's inline namespace, as allowlists match them.
  std::pair<const char *, const char *> Cases[] = {
      {"c:@F@cfun", "cfun"},
      {"c:@N@llvm@F@succ_size#*1$@N@llvm@S@BasicBlock#", "llvm::succ_size"},
      {"c:@N@llvm@S@ValueHandleBase@F@clearValPtr#",
       "llvm::ValueHandleBase::clearValPtr"},
      {"c:@N@llvm@S@ECError@F@setErrorCode#$@N@std@N@__1@S@error_code#",
       "llvm::ECError::setErrorCode"},
      // Constructors, destructors and operators.
      {"c:@N@llvm@S@PHINode@F@PHINode#*$@N@llvm@S@Type#i#",
       "llvm::PHINode::PHINode"},
      {"c:@N@llvm@S@Box@F@~Box#", "llvm::Box::~Box"},
      {"c:@N@llvm@S@ArrayRef>#$@N@llvm@S@Rec@F@operator[]#l#1",
       "llvm::ArrayRef::operator[]"},
      {"c:@N@llvm@S@FenceInst@F@operator delete#*v#S",
       "llvm::FenceInst::operator delete"},
      {"c:@N@llvm@S@CallbackVH@F@operator llvm::Value *#1",
       "llvm::CallbackVH::operator (conversion)"},
      {"c:@N@llvm@F@operator<<<#p1c>#&$@N@llvm@S@raw_ostream#",
       "llvm::operator<<"},
      // Templates: arguments of the classes, of the function, and records
      // in them.
      {"c:@N@llvm@F@isa<#p1$@N@llvm@S@DISubprogram#*$@N@llvm@S@Metadata>#&1S1_"
       "#",
       "llvm::isa"},
      {"c:@N@llvm@S@isa_impl_wrap>#$@N@llvm@S@FuncletPadInst#1*1$@N@llvm@S@"
       "Instruction#S1_@F@doit#&1S1_#S",
       "llvm::isa_impl_wrap::doit"},
      {"c:@N@llvm@S@iterator_range>#$@N@llvm@S@SplittingIterator@F@begin#1",
       "llvm::iterator_range::begin"},
      {"c:@N@llvm@S@ValueMapCallbackVH>#*1$@N@llvm@S@Value#k#$@N@llvm@S@"
       "Module@S@GUIDMapConfig@F@Unwrap#1",
       "llvm::ValueMapCallbackVH::Unwrap"},
      {"c:@N@llvm@S@Value@S@use_iterator_impl>#1$@N@llvm@S@Use@F@operator++#",
       "llvm::Value::use_iterator_impl::operator++"},
      {"c:@N@llvm@S@IntervalMap>#k#k#Vi4#$@N@llvm@S@IntervalMapHalfOpenInfo>#"
       "k@S@const_iterator@F@valid#1",
       "llvm::IntervalMap::const_iterator::valid"},
      {"c:@N@llvm@S@PointerUnion>#p2*$@N@llvm@S@ValueAsMetadata*S0_@F@"
       "getOpaqueValue#1",
       "llvm::PointerUnion::getOpaqueValue"},
      // Lambdas, in a function and as template arguments.
      {"c:@N@llvm@S@MDNodeKeyImpl>#$@N@llvm@S@DISubrange@F@isKeyOf#*1S0_#1@Sa"
       "@F@operator()#*$@N@llvm@S@Metadata#S2_#1",
       "llvm::MDNodeKeyImpl::isKeyOf::(lambda)::operator()"},
      {"c:@N@llvm@S@function_ref>#Fb(#C)@F@callback_fn<#$@N@llvm@S@StringRef@"
       "F@find_if_not#$@N@llvm@S@function_ref>#S0_#l#1@Sa>#L#C#S",
       "llvm::function_ref::callback_fn"},
      // Internal linkage: the file is dropped.
      {"c:Verifier.cpp@aN@S@Verifier@F@verifyCompileUnits#",
       "(anonymous namespace)::Verifier::verifyCompileUnits"},
      {"c:a.cpp@F@sh#*I#", "sh"},
      // Names that only start like an operator.
      {"c:@F@operatorName#*I#", "operatorName"},
      {"c:@S@A@F@operators#", "A::operators"},
      // Variables, and Objective-C.
      {"c:@N@llvm@S@Foo@Count", "llvm::Foo::Count"},
      {"c:a.cpp@gCounter", "gCounter"},
      {"c:objc(cs)Foo(im)bar:", "Foo::bar:"},
      {"", ""},
  };
  for (auto [USR, Name] : Cases)
    EXPECT_EQ(getReadableNameFromUSR(USR), Name) << USR;
}

TEST(UnsafetyScoreNamesTest, MalformedUSRsEndQuickly) {
  // A huge count of template arguments that are not there, and deeply
  // nested template template parameters, are not followed for long.
  (void)getReadableNameFromUSR("c:@ST>4294967295?@S@A");
  std::string Nested = "c:@ST";
  for (int I = 0; I < 100000; ++I)
    Nested += ">1#t";
  Nested += "@S@B";
  (void)getReadableNameFromUSR(Nested);
}

TEST(UnsafetyScoreNamesTest, NamesEntitiesFromUSRs) {
  UnsafetyScoreResult R;
  EntityIdTable Ids;
  EntityId F = Ids.getId(EntityName("c:@N@ns@F@f#", "", {}));
  EntityId T = Ids.getId(EntityName("c:@N@ns@F@g#", "", {}));
  R.Entities = {ChargedEntity{F, std::nullopt, false},
                ChargedEntity{T, std::nullopt, false}};
  EntityName PName("c:@N@ns@F@f#", "2", {});
  EntityId P = Ids.getId(PName);
  R.Entities.push_back(ChargedEntity{P, std::nullopt, false});
  std::vector<std::string> Names = nameEntitiesFromUSRs(R, Ids);
  ASSERT_EQ(Names.size(), 3u);
  EXPECT_EQ(Names[0], "ns::f");
  EXPECT_EQ(Names[1], "ns::g");
  // A parameter is named after its function, by its index from 0.
  EXPECT_EQ(Names[2], "ns::f::(parameter 1)");
}
