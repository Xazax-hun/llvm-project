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
#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Testing/Support/Error.h"
#include "gmock/gmock.h"

#include <memory>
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
  EXPECT_EQ(readFile("wpa.json"),
            "{\"id_table\":[{\"id\":0,\"name\":{\"namespace\":[{\"kind\":"
            "\"LinkUnit\",\"name\":\"lu\"}],\"suffix\":\"\",\"usr\":\"c:@F@foo"
            "\"}}],\"results\":[],\"type\":\"WPASuite\"}\n");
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

TEST_F(JSONFormatOutputLayoutTest, FailedWPASuiteWriteRemovesFile) {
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

} // anonymous namespace
