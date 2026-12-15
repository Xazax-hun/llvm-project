//===- OutputLayoutTest.cpp -----------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Unit tests for the layout of the files JSONFormat writes: compact by
// default, indented when pretty printing is selected, and in both cases
// exactly what printing the document as one JSON value gives, although the
// writers stream it.
//
//===----------------------------------------------------------------------===//

#include "JSONFormatTest.h"

#include "clang/ScalableStaticAnalysis/Core/Serialization/JSONFormat.h"
#include "clang/ScalableStaticAnalysis/Core/WholeProgramAnalysis/AnalysisResult.h"
#include "clang/ScalableStaticAnalysis/Core/WholeProgramAnalysis/WPASuite.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Testing/Support/Error.h"
#include "gmock/gmock.h"

#include <memory>
#include <optional>
#include <string>

using namespace clang::ssaf;
using namespace llvm;
using ::testing::AllOf;
using ::testing::HasSubstr;

namespace {

class JSONFormatOutputLayoutTest : public JSONFormatTest {
protected:
  using WriteFn =
      llvm::function_ref<llvm::Error(JSONFormat &Format, StringRef Path)>;

  std::string readFile(StringRef FileName) const {
    auto Buffer = MemoryBuffer::getFile(makePath(FileName));
    if (!Buffer) {
      ADD_FAILURE() << "cannot read '" << FileName.str() << "'";
      return "";
    }
    return (*Buffer)->getBuffer().str();
  }

  /// Writes an artifact with \p Write once compactly and once pretty printed,
  /// to \p Stem.json and \p Stem.pretty.json. Checks that each file is
  /// byte-for-byte the JSON value it holds printed in the same layout, and that
  /// both hold the same value. Returns that value.
  json::Value expectLayouts(StringRef Stem, WriteFn Write) {
    std::string CompactName = (Stem + ".json").str();
    std::string PrettyName = (Stem + ".pretty.json").str();

    JSONFormat Compact;
    EXPECT_THAT_ERROR(Write(Compact, makePath(CompactName)), Succeeded());

    JSONFormat Pretty;
    Pretty.setPrettyPrint(true);
    EXPECT_THAT_ERROR(Write(Pretty, makePath(PrettyName)), Succeeded());

    std::string CompactText = readFile(CompactName);
    std::string PrettyText = readFile(PrettyName);

    // One line, terminated.
    EXPECT_EQ(llvm::count(CompactText, '\n'), 1);
    EXPECT_TRUE(StringRef(CompactText).ends_with("\n"));
    EXPECT_GT(llvm::count(PrettyText, '\n'), 1);

    auto CompactValue = json::parse(CompactText);
    if (!CompactValue) {
      ADD_FAILURE() << toString(CompactValue.takeError());
      return nullptr;
    }
    auto PrettyValue = json::parse(PrettyText);
    if (!PrettyValue) {
      ADD_FAILURE() << toString(PrettyValue.takeError());
      return nullptr;
    }

    EXPECT_EQ(CompactText, formatv("{0}\n", *CompactValue).str());
    EXPECT_EQ(PrettyText, formatv("{0:2}\n", *PrettyValue).str());
    EXPECT_EQ(*CompactValue, *PrettyValue);

    return std::move(*CompactValue);
  }

  /// A TU summary with two entities, each with a summary of a different
  /// analysis.
  static TUSummary makeTUSummary(StringRef TUName) {
    TUSummary S(Triple("arm64-apple-macosx"),
                BuildNamespace(BuildNamespaceKind::CompilationUnit, TUName));
    NestedBuildNamespace NS = NestedBuildNamespace::makeCompilationUnit(TUName);
    EntityId Foo = getIdTable(S).getId(EntityName{"c:@F@foo", "", NS});
    EntityId Bar = getIdTable(S).getId(EntityName{"c:@F@bar", "", NS});
    getLinkageTable(S).emplace(Foo, EntityLinkage(EntityLinkageType::External));
    getLinkageTable(S).emplace(Bar, EntityLinkage(EntityLinkageType::Internal));

    auto Pairs = std::make_unique<PairsEntitySummaryForJSONFormatTest>();
    Pairs->Pairs = {{Foo, Bar}, {Bar, Foo}};
    getData(S)[SummaryName("PairsEntitySummaryForJSONFormatTest")][Foo] =
        std::move(Pairs);

    auto Tags = std::make_unique<TagsEntitySummaryForJSONFormatTest>();
    Tags->Tags = {"plain", "needs \"escaping\"\n\t\\"};
    getData(S)[SummaryName("TagsEntitySummaryForJSONFormatTest")][Bar] =
        std::move(Tags);

    return S;
  }

  /// The LU summary with the entities of makeTUSummary.
  static LUSummary makeLUSummary() {
    LUSummary S(Triple("arm64-apple-macosx"),
                NestedBuildNamespace::makeLinkUnit("lu"));
    NestedBuildNamespace NS = NestedBuildNamespace::makeLinkUnit("lu");
    EntityId Foo = getIdTable(S).getId(EntityName{"c:@F@foo", "", NS});
    EntityId Bar = getIdTable(S).getId(EntityName{"c:@F@bar", "", NS});
    getLinkageTable(S).emplace(Foo, EntityLinkage(EntityLinkageType::External));
    getLinkageTable(S).emplace(Bar, EntityLinkage(EntityLinkageType::Internal));

    auto Pairs = std::make_unique<PairsEntitySummaryForJSONFormatTest>();
    Pairs->Pairs = {{Bar, Foo}};
    getData(S)[SummaryName("PairsEntitySummaryForJSONFormatTest")][Foo] =
        std::move(Pairs);

    auto Tags = std::make_unique<TagsEntitySummaryForJSONFormatTest>();
    Tags->Tags = {"x"};
    getData(S)[SummaryName("TagsEntitySummaryForJSONFormatTest")][Bar] =
        std::move(Tags);

    return S;
  }

  TUSummaryEncoding readTUSummaryEncoding(StringRef FileName) const {
    auto E = JSONFormat().readTUSummaryEncoding(makePath(FileName));
    if (!E) {
      ADD_FAILURE() << toString(E.takeError());
      return TUSummaryEncoding(
          Triple("arm64-apple-macosx"),
          BuildNamespace(BuildNamespaceKind::CompilationUnit, "error"));
    }
    return std::move(*E);
  }

  LUSummaryEncoding readLUSummaryEncoding(StringRef FileName) const {
    auto E = JSONFormat().readLUSummaryEncoding(makePath(FileName));
    if (!E) {
      ADD_FAILURE() << toString(E.takeError());
      return LUSummaryEncoding(Triple("arm64-apple-macosx"),
                               NestedBuildNamespace::makeLinkUnit("error"));
    }
    return std::move(*E);
  }

  StaticLibrary makeStaticLibrary(StringRef Arch) {
    std::string TriplePrefix = (Arch + "-apple-macosx").str();
    StaticLibrary L(Triple(TriplePrefix),
                    BuildNamespace(BuildNamespaceKind::StaticLibrary, "lib"));
    for (StringRef TU : {"a.cpp", "b.cpp"}) {
      TUSummary S = makeTUSummary(TU);
      getTargetTriple(S) = Triple(TriplePrefix);
      std::string Name = (Arch + "-" + TU + ".json").str();
      EXPECT_THAT_ERROR(JSONFormat().writeTUSummary(S, makePath(Name)),
                        Succeeded());
      getMembers(L).insert(
          std::make_unique<TUSummaryEncoding>(readTUSummaryEncoding(Name)));
    }
    return L;
  }
};

// ============================================================================
// Compact and pretty layouts of every artifact
// ============================================================================

TEST_F(JSONFormatOutputLayoutTest, TUSummary) {
  TUSummary S = makeTUSummary("test.cpp");
  expectLayouts("tu", [&](JSONFormat &F, StringRef Path) {
    return F.writeTUSummary(S, Path);
  });

  // The keys come out sorted at every level, including the streamed ones.
  EXPECT_THAT(
      readFile("tu.json"),
      ::testing::StartsWith("{\"data\":[{\"summary_data\":[{\"entity_id\":"));
  EXPECT_THAT(readFile("tu.json"),
              HasSubstr("],\"summary_name\":"
                        "\"PairsEntitySummaryForJSONFormatTest\"}"));
  EXPECT_THAT(readFile("tu.json"),
              ::testing::EndsWith(
                  "\"target_triple\":\"arm64-apple-macosx\",\"tu_namespace\":{"
                  "\"kind\":\"CompilationUnit\",\"name\":\"test.cpp\"},"
                  "\"type\":\"TUSummary\"}\n"));

  // Reading the compact file back gives the same summary.
  ASSERT_THAT_EXPECTED(JSONFormat().readTUSummary(makePath("tu.json")),
                       Succeeded());
}

TEST_F(JSONFormatOutputLayoutTest, TUSummaryEncoding) {
  TUSummary S = makeTUSummary("test.cpp");
  ASSERT_THAT_ERROR(JSONFormat().writeTUSummary(S, makePath("decoded.json")),
                    Succeeded());
  TUSummaryEncoding E = readTUSummaryEncoding("decoded.json");

  expectLayouts("enc", [&](JSONFormat &F, StringRef Path) {
    return F.writeTUSummaryEncoding(E, Path);
  });

  // Passing the encoding through leaves the file as it was.
  EXPECT_EQ(readFile("enc.json"), readFile("decoded.json"));
}

TEST_F(JSONFormatOutputLayoutTest, LUSummary) {
  LUSummary S = makeLUSummary();
  expectLayouts("lu", [&](JSONFormat &F, StringRef Path) {
    return F.writeLUSummary(S, Path);
  });
  ASSERT_THAT_EXPECTED(JSONFormat().readLUSummary(makePath("lu.json")),
                       Succeeded());
}

TEST_F(JSONFormatOutputLayoutTest, LUSummaryEncoding) {
  LUSummary S = makeLUSummary();
  ASSERT_THAT_ERROR(JSONFormat().writeLUSummary(S, makePath("decoded.json")),
                    Succeeded());
  LUSummaryEncoding E = readLUSummaryEncoding("decoded.json");

  expectLayouts("enc", [&](JSONFormat &F, StringRef Path) {
    return F.writeLUSummaryEncoding(E, Path);
  });
  EXPECT_EQ(readFile("enc.json"), readFile("decoded.json"));
}

TEST_F(JSONFormatOutputLayoutTest, StaticLibrary) {
  StaticLibrary L = makeStaticLibrary("arm64");
  json::Value V = expectLayouts("lib", [&](JSONFormat &F, StringRef Path) {
    return F.writeStaticLibrary(L, Path);
  });

  const json::Array *Members = V.getAsObject()->getArray("members");
  ASSERT_TRUE(Members);
  EXPECT_EQ(Members->size(), 2u);
  ASSERT_THAT_EXPECTED(JSONFormat().readStaticLibrary(makePath("lib.json")),
                       Succeeded());

  // A library too large to report errors as parsing it whole would, read
  // member by member.
  std::string Large = readFile("lib.json");
  Large.insert(1, std::string(2u << 20, ' '));
  ASSERT_THAT_EXPECTED(writeJSON(Large, "large.json"), Succeeded());
  EXPECT_THAT_EXPECTED(JSONFormat().readStaticLibrary(makePath("large.json")),
                       Succeeded());
}

TEST_F(JSONFormatOutputLayoutTest, MultiArchStaticLibrary) {
  MultiArchStaticLibrary M(
      BuildNamespace(BuildNamespaceKind::MultiArchStaticLibrary, "lib"));
  for (StringRef Arch : {"arm64", "x86_64"}) {
    getMembers(M).insert(
        std::make_unique<StaticLibrary>(makeStaticLibrary(Arch)));
  }

  expectLayouts("multi", [&](JSONFormat &F, StringRef Path) {
    return F.writeMultiArchStaticLibrary(M, Path);
  });
  ASSERT_THAT_EXPECTED(
      JSONFormat().readMultiArchStaticLibrary(makePath("multi.json")),
      Succeeded());
}

TEST_F(JSONFormatOutputLayoutTest, MultiArchSharedLibrary) {
  MultiArchSharedLibrary M(NestedBuildNamespace::makeLinkUnit("lu"));
  for (StringRef Arch : {"arm64", "x86_64"}) {
    LUSummary S = makeLUSummary();
    getTargetTriple(S) = Triple((Arch + "-apple-macosx").str());
    std::string Name = (Arch + "-lu.json").str();
    ASSERT_THAT_ERROR(JSONFormat().writeLUSummary(S, makePath(Name)),
                      Succeeded());
    getMembers(M).insert(
        std::make_unique<LUSummaryEncoding>(readLUSummaryEncoding(Name)));
  }

  expectLayouts("multi", [&](JSONFormat &F, StringRef Path) {
    return F.writeMultiArchSharedLibrary(M, Path);
  });
  ASSERT_THAT_EXPECTED(
      JSONFormat().readMultiArchSharedLibrary(makePath("multi.json")),
      Succeeded());
}

TEST_F(JSONFormatOutputLayoutTest, WPASuite) {
  WPASuite Suite = makeWPASuite();
  getIdTable(Suite).getId(
      EntityName{"c:@F@foo", "", NestedBuildNamespace::makeLinkUnit("lu")});

  expectLayouts("wpa", [&](JSONFormat &F, StringRef Path) {
    return F.writeWPASuite(Suite, Path);
  });
  // The id table keeps only the entities the results refer to: none here.
  EXPECT_EQ(readFile("wpa.json"),
            "{\"id_table\":[],\"results\":[],\"type\":\"WPASuite\"}\n");
}

TEST_F(JSONFormatOutputLayoutTest, PrettyPrintCanBeTurnedOff) {
  TUSummary S = makeTUSummary("test.cpp");
  JSONFormat Format;
  Format.setPrettyPrint(true);
  Format.setPrettyPrint(false);
  ASSERT_THAT_ERROR(Format.writeTUSummary(S, makePath("tu.json")), Succeeded());
  EXPECT_EQ(llvm::count(readFile("tu.json"), '\n'), 1);
}

// ============================================================================
// A write that fails part way leaves no file behind
// ============================================================================

TEST_F(JSONFormatOutputLayoutTest, FailedTUSummaryWriteRemovesFile) {
  TUSummary S = makeTUSummary("test.cpp");
  // Sorted after the registered summaries, so they are written before the
  // writer reaches this one.
  EntityId Foo = getIdTable(S).getId(EntityName{
      "c:@F@foo", "", NestedBuildNamespace::makeCompilationUnit("test.cpp")});
  getData(S)[SummaryName("UnregisteredEntitySummaryForJSONFormatTest")][Foo] =
      std::make_unique<UnregisteredEntitySummaryForJSONFormatTest>();

  EXPECT_THAT_ERROR(JSONFormat().writeTUSummary(S, makePath("tu.json")),
                    FailedWithMessage(HasSubstr("no FormatInfo registered")));
  EXPECT_FALSE(sys::fs::exists(makePath("tu.json")));
}

struct UnregisteredResultForJSONFormatTest final : AnalysisResult {};

TEST_F(JSONFormatOutputLayoutTest, WPASuiteWithUnregisteredResultWritesNoFile) {
  WPASuite Suite = makeWPASuite();
  getData(Suite)[AnalysisName("UnregisteredResultForJSONFormatTest")] =
      std::make_unique<UnregisteredResultForJSONFormatTest>();

  EXPECT_THAT_ERROR(
      JSONFormat().writeWPASuite(Suite, makePath("wpa.json")),
      FailedWithMessage(AllOf(
          HasSubstr("writing WPASuite to file"),
          HasSubstr("no support registered for analysis: "
                    "AnalysisName(UnregisteredResultForJSONFormatTest)"))));
  EXPECT_FALSE(sys::fs::exists(makePath("wpa.json")));
}

// ============================================================================
// Results whose codecs have stream hooks
// ============================================================================

/// A result refering to an entity, with a member "big" a read hook keeps as
/// text. Hooks<N> chooses which hooks its codec has.
template <int N> struct HookedResultForJSONFormatTest final : AnalysisResult {
  static AnalysisName analysisName() {
    return AnalysisName("HookedResultForJSONFormatTest" + std::to_string(N));
  }
  std::optional<EntityId> Ref;
  /// "raw:" and the text of "big" if it was kept as text, else "parsed:" and
  /// its value printed.
  std::string Big;
};

template <int N>
json::Object serializeHooked(const HookedResultForJSONFormatTest<N> &R,
                             JSONFormat::EntityIdToJSONFn ToJSON) {
  return json::Object{{"big", json::Array{1, 2}}, {"ref", ToJSON(*R.Ref)}};
}

template <int N>
void writeHooked(const AnalysisResult &R, json::OStream &J,
                 JSONFormat::EntityIdToJSONFn ToJSON) {
  J.object([&] {
    J.attributeArray("big", [&] {
      J.value(1);
      J.value(2);
    });
    J.attribute(
        "ref",
        ToJSON(*static_cast<const HookedResultForJSONFormatTest<N> &>(R).Ref));
  });
}

template <int N>
Expected<std::unique_ptr<AnalysisResult>>
readHooked(const json::Object &Obj, const JSONFormat::RawMembers &Raw,
           JSONFormat::EntityIdFromJSONFn FromJSON) {
  auto R = std::make_unique<HookedResultForJSONFormatTest<N>>();
  const json::Object *Ref = Obj.getObject("ref");
  if (!Ref)
    return createStringError("no ref");
  auto Id = FromJSON(*Ref);
  if (!Id)
    return Id.takeError();
  R->Ref = *Id;
  if (const json::Value *Big = Obj.get("big"))
    R->Big = formatv("parsed:{0}", *Big).str();
  else
    R->Big = ("raw:" + Raw.Members.lookup("big")).str();
  return std::move(R);
}

template <int N>
Expected<std::unique_ptr<AnalysisResult>>
deserializeHooked(const json::Object &Obj,
                  JSONFormat::EntityIdFromJSONFn FromJSON) {
  return readHooked<N>(Obj, JSONFormat::RawMembers(), FromJSON);
}

// The raw keys are given in a temporary list.
JSONFormat::AnalysisResultRegistry::Add<HookedResultForJSONFormatTest<0>>
    RegisterBothHooks(serializeHooked<0>, deserializeHooked<0>,
                      {writeHooked<0>, readHooked<0>, {"big"}});
JSONFormat::AnalysisResultRegistry::Add<HookedResultForJSONFormatTest<1>>
    RegisterWriteHook(serializeHooked<1>, deserializeHooked<1>,
                      {writeHooked<1>, nullptr, {}});
JSONFormat::AnalysisResultRegistry::Add<HookedResultForJSONFormatTest<2>>
    RegisterReadHook(serializeHooked<2>, deserializeHooked<2>,
                     {nullptr, readHooked<2>, {"big"}});

TEST_F(JSONFormatOutputLayoutTest, StreamHooksAreOptional) {
  WPASuite Suite = makeWPASuite();
  auto NS = NestedBuildNamespace::makeLinkUnit("lu");
  getIdTable(Suite).getId(EntityName{"c:@F@unused", "", NS});
  EntityId Foo = getIdTable(Suite).getId(EntityName{"c:@F@foo", "", NS});
  auto Add = [&](auto R) {
    R->Ref = Foo;
    getData(Suite)[std::decay_t<decltype(*R)>::analysisName()] = std::move(R);
  };
  Add(std::make_unique<HookedResultForJSONFormatTest<0>>());
  Add(std::make_unique<HookedResultForJSONFormatTest<1>>());
  Add(std::make_unique<HookedResultForJSONFormatTest<2>>());

  json::Value File = expectLayouts("wpa", [&](JSONFormat &F, StringRef Path) {
    return F.writeWPASuite(Suite, Path);
  });
  // Written by the hook or the serializer alike; only foo is referred to.
  const json::Array *Results = File.getAsObject()->getArray("results");
  ASSERT_TRUE(Results);
  ASSERT_EQ(Results->size(), 3u);
  for (const json::Value &Entry : *Results)
    EXPECT_EQ(*Entry.getAsObject()->get("result"),
              json::Value(json::Object{{"big", json::Array{1, 2}},
                                       {"ref", json::Object{{"@", 1}}}}));
  EXPECT_EQ(File.getAsObject()->getArray("id_table")->size(), 1u);

  auto Read = JSONFormat().readWPASuite(makePath("wpa.json"));
  ASSERT_THAT_EXPECTED(Read, Succeeded());
  auto BigOf = [&](auto *Tag) {
    using R = std::remove_pointer_t<decltype(Tag)>;
    const auto &Result =
        static_cast<const R &>(*getData(*Read).at(R::analysisName()));
    EXPECT_EQ(getEntities(getIdTable(*Read)).begin()->second, *Result.Ref);
    return Result.Big;
  };
  // A read hook keeps "big" as text; the deserializer gets it parsed.
  EXPECT_EQ(BigOf((HookedResultForJSONFormatTest<0> *)nullptr), "raw:[1,2]");
  EXPECT_EQ(BigOf((HookedResultForJSONFormatTest<1> *)nullptr), "parsed:[1,2]");
  EXPECT_EQ(BigOf((HookedResultForJSONFormatTest<2> *)nullptr), "raw:[1,2]");
}

} // anonymous namespace
