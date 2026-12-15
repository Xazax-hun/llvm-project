//===- LinkMergeTest.cpp --------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Unit tests for how the linker merges the duplicate entity summaries of
// files JSONFormat reads.
//
//===----------------------------------------------------------------------===//

#include "JSONFormatTest.h"

#include "clang/ScalableStaticAnalysis/Core/EntityLinker/EntityLinker.h"
#include "clang/ScalableStaticAnalysis/Core/EntityLinker/EntitySummaryMerger.h"
#include "clang/ScalableStaticAnalysis/Core/Serialization/JSONFormat.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Testing/Support/Error.h"
#include "gmock/gmock.h"

#include <set>
#include <string>

using namespace clang::ssaf;
using namespace llvm;

namespace {

constexpr const char *MergeSummaryName = "LinkMergeSummaryForJSONFormatTest";

struct LinkMergeSummary final : EntitySummary {
  SummaryName getSummaryName() const override {
    return SummaryName(MergeSummaryName);
  }
  std::set<std::string> Tags;
};

json::Object serializeLinkMerge(const EntitySummary &S,
                                JSONFormat::EntityIdToJSONFn) {
  json::Array Tags;
  for (const std::string &T : static_cast<const LinkMergeSummary &>(S).Tags)
    Tags.push_back(T);
  return json::Object{{"tags", std::move(Tags)}};
}

Expected<std::unique_ptr<EntitySummary>>
deserializeLinkMerge(const json::Object &Obj, EntityIdTable &,
                     JSONFormat::EntityIdFromJSONFn) {
  auto Result = std::make_unique<LinkMergeSummary>();
  for (const json::Value &T : *Obj.getArray("tags"))
    Result->Tags.insert(T.getAsString()->str());
  return std::move(Result);
}

struct LinkMergeFormatInfo final : JSONFormat::FormatInfo {
  LinkMergeFormatInfo()
      : JSONFormat::FormatInfo(SummaryName(MergeSummaryName),
                               serializeLinkMerge, deserializeLinkMerge) {}
};

Registry<JSONFormat::FormatInfo>::Add<LinkMergeFormatInfo>
    RegisterLinkMergeFormatInfo(MergeSummaryName, "For LinkMergeTest");

/// Merges the sets of tags, a union, and counts the merges.
struct CountingMerger final : EntitySummaryMerger {
  static inline unsigned Merges = 0;
  void merge(EntitySummary &Into, const EntitySummary &From) const override {
    ++Merges;
    for (const std::string &T :
         static_cast<const LinkMergeSummary &>(From).Tags)
      static_cast<LinkMergeSummary &>(Into).Tags.insert(T);
  }
  bool isIdempotent() const override { return true; }
};

EntitySummaryMergerRegistry::Add<CountingMerger>
    RegisterCountingMerger(MergeSummaryName, "For LinkMergeTest");

class LinkMergeTest : public JSONFormatTest {
protected:
  /// Writes a TU summary named \p Name in which the external entity f has
  /// \p Tags, and returns its path.
  std::string writeTU(StringRef Name, StringRef Tags) {
    std::string Text = formatv(
        R"({{"data":[{{"summary_data":[{{"entity_id":0,"entity_summary":)"
        R"({{"tags":[{0}]}}],"summary_name":"{1}"}],)"
        R"("id_table":[{{"id":0,"name":{{"suffix":"","usr":"c:@F@f"}}],)"
        R"("linkage_table":[{{"id":0,"linkage":{{"type":"External"}}],)"
        R"("target_triple":"arm64-apple-macosx",)"
        R"("tu_namespace":{{"kind":"CompilationUnit","name":"{2}"},)"
        R"("type":"TUSummary"})",
        Tags, MergeSummaryName, Name);
    auto Path = writeJSON(Text, (Name + ".json").str());
    EXPECT_THAT_EXPECTED(Path, Succeeded());
    return Path ? Path->str().str() : "";
  }

  /// Links \p TUs (name, tags of f) and returns the summary of f, as text.
  std::string link(ArrayRef<std::pair<StringRef, StringRef>> TUs) {
    JSONFormat Format;
    EntityLinker Linker(Triple("arm64-apple-macosx"),
                        NestedBuildNamespace(BuildNamespace(
                            BuildNamespaceKind::LinkUnit, "lu")));
    for (auto [Name, Tags] : TUs) {
      auto TU = Format.readTUSummaryEncoding(writeTU(Name, Tags));
      if (!TU) {
        ADD_FAILURE() << toString(TU.takeError());
        return "";
      }
      EXPECT_THAT_ERROR(
          Linker.link(std::make_unique<TUSummaryEncoding>(std::move(*TU))),
          Succeeded());
    }
    std::string Path = makePath("lu.json").str().str();
    EXPECT_THAT_ERROR(
        Format.writeLUSummaryEncoding(std::move(Linker).takeOutput(), Path),
        Succeeded());
    auto LU = readJSONFromFile("lu.json");
    if (!LU) {
      ADD_FAILURE() << toString(LU.takeError());
      return "";
    }
    const json::Value &Summary =
        (*(*LU->getAsObject()->getArray("data"))[0].getAsObject()->getArray(
            "summary_data"))[0]
            .getAsObject()
            ->getObject("entity_summary")
            ->operator[]("tags");
    std::string Out;
    raw_string_ostream(Out) << Summary;
    return Out;
  }

  void SetUp() override {
    JSONFormatTest::SetUp();
    CountingMerger::Merges = 0;
  }
};

TEST_F(LinkMergeTest, SkipsCopiesOfWhatIsMergedAlready) {
  // The first copy is merged; the others are copies of what the summary
  // started from.
  EXPECT_EQ(link({{"tu1", R"("a")"}, {"tu2", R"("a")"}, {"tu3", R"("a")"}}),
            R"(["a"])");
  EXPECT_EQ(CountingMerger::Merges, 1u);
}

TEST_F(LinkMergeTest, MergesWhatDiffers) {
  EXPECT_EQ(link({{"tu1", R"("a")"},
                  {"tu2", R"("b")"},
                  {"tu3", R"("a")"},
                  {"tu4", R"("a","b")"},
                  {"tu5", R"("c")"}}),
            R"(["a","b","c"])");
  // tu3 is what the summary started from, and tu4 what it is after tu2.
  EXPECT_EQ(CountingMerger::Merges, 2u);
}

TEST_F(LinkMergeTest, MergesOnceEvenIfTheSame) {
  // A merge may rewrite a summary into a normal form: the first copy is
  // merged even when it is the same.
  EXPECT_EQ(link({{"tu1", R"("b","a")"}, {"tu2", R"("b","a")"}}),
            R"(["a","b"])");
  EXPECT_EQ(CountingMerger::Merges, 1u);
}

TEST_F(LinkMergeTest, PatchesNoTextInStrings) {
  // Text that reads as an entity id inside a string is not one: the ids of
  // tu2 are patched (0 is g there, 1 in the link unit), its strings not.
  auto Write = [&](StringRef Name, StringRef Ids, unsigned F) {
    std::string Text = formatv(
        R"({{"data":[{{"summary_data":[{{"entity_id":{0},"entity_summary":)"
        R"({{"tags":["{{\"@\":0}","a\\\"{{\"@\":0}"]}}],)"
        R"("summary_name":"{1}"}],"id_table":[{2}],)"
        R"("linkage_table":[{{"id":0,"linkage":{{"type":"External"}},)"
        R"({{"id":1,"linkage":{{"type":"External"}}],)"
        R"("target_triple":"arm64-apple-macosx",)"
        R"("tu_namespace":{{"kind":"CompilationUnit","name":"{3}"},)"
        R"("type":"TUSummary"})",
        F, MergeSummaryName, Ids, Name);
    auto Path = writeJSON(Text, (Name + ".json").str());
    EXPECT_THAT_EXPECTED(Path, Succeeded());
    return Path ? Path->str().str() : "";
  };
  JSONFormat Format;
  EntityLinker Linker(
      Triple("arm64-apple-macosx"),
      NestedBuildNamespace(BuildNamespace(BuildNamespaceKind::LinkUnit, "lu")));
  std::string TU1 = Write("tu1",
                          R"({"id":0,"name":{"suffix":"","usr":"c:@F@f"}},)"
                          R"({"id":1,"name":{"suffix":"","usr":"c:@F@g"}})",
                          0);
  std::string TU2 = Write("tu2",
                          R"({"id":0,"name":{"suffix":"","usr":"c:@F@g"}},)"
                          R"({"id":1,"name":{"suffix":"","usr":"c:@F@f"}})",
                          1);
  for (const std::string &Path : {TU1, TU2}) {
    auto TU = Format.readTUSummaryEncoding(Path);
    ASSERT_THAT_EXPECTED(TU, Succeeded());
    ASSERT_THAT_ERROR(
        Linker.link(std::make_unique<TUSummaryEncoding>(std::move(*TU))),
        Succeeded());
  }
  // The copy of tu2 is the same as the summary of tu1: not merged again
  // after its first merge, and nothing in it changes.
  EXPECT_EQ(CountingMerger::Merges, 1u);
  std::string Path = makePath("lu.json").str().str();
  ASSERT_THAT_ERROR(
      Format.writeLUSummaryEncoding(std::move(Linker).takeOutput(), Path),
      Succeeded());
  auto LU = readJSONFromFile("lu.json");
  ASSERT_THAT_EXPECTED(LU, Succeeded());
  std::string Out;
  raw_string_ostream(Out)
      << (*(*LU->getAsObject()->getArray("data"))[0].getAsObject()->getArray(
             "summary_data"))[0]
             .getAsObject()
             ->getObject("entity_summary")
             ->operator[]("tags");
  EXPECT_EQ(Out, R"(["a\\\"{\"@\":0}","{\"@\":0}"])");
}

} // namespace
