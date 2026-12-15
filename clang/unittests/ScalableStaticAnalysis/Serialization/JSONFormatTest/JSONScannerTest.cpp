//===- JSONScannerTest.cpp ------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Unit tests for the scanner that splits large JSON documents into the text
// of their members and elements without parsing them whole.
//
//===----------------------------------------------------------------------===//

#include "../../../../lib/ScalableStaticAnalysis/Core/Serialization/JSONFormat/JSONFormatImpl.h"
#include "JSONFormatTest.h"

#include "llvm/Testing/Support/Error.h"
#include "gmock/gmock.h"

#include <string>
#include <vector>

using namespace clang::ssaf;
using namespace llvm;
using ::testing::AllOf;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::Not;

namespace {

/// Splits \p Text, keeping the members in \p RawKeys as text.
llvm::Error split(StringRef Text, ArrayRef<StringRef> RawKeys,
                  json::Object &Small, RawMembers &Raw) {
  return scanJSONObject(Text, RawKeys, Small, Raw);
}

std::string splitError(StringRef Text, ArrayRef<StringRef> RawKeys = {}) {
  json::Object Small;
  RawMembers Raw;
  llvm::Error Err = split(Text, RawKeys, Small, Raw);
  if (!Err)
    return "<success>";
  return toString(std::move(Err));
}

/// The text of each element of \p Text, a JSON array.
std::vector<std::string> elements(StringRef Text) {
  std::vector<std::string> Result;
  EXPECT_THAT_ERROR(forEachJSONArrayElementText(
                        Text, nullptr,
                        [&](size_t Index, StringRef Element) -> llvm::Error {
                          EXPECT_EQ(Index, Result.size());
                          Result.push_back(Element.str());
                          return llvm::Error::success();
                        }),
                    Succeeded());
  return Result;
}

std::string arrayError(StringRef Text) {
  llvm::Error Err = forEachJSONArrayElementText(
      Text, nullptr,
      [](size_t, StringRef) -> llvm::Error { return llvm::Error::success(); });
  if (!Err)
    return "<success>";
  return toString(std::move(Err));
}

TEST(JSONScannerTest, EscapedQuoteAndBackslash) {
  json::Object Small;
  RawMembers Raw;
  ASSERT_THAT_ERROR(
      split(R"({"a":"x\"}y","b":"\\","c":["\"]",  "\\"]})", {"c"}, Small, Raw),
      Succeeded());
  EXPECT_EQ(Small.getString("a"), "x\"}y");
  EXPECT_EQ(Small.getString("b"), "\\");
  EXPECT_EQ(Raw.Members.lookup("c"), R"(["\"]",  "\\"])");
}

TEST(JSONScannerTest, BracketsInsideStrings) {
  json::Object Small;
  RawMembers Raw;
  ASSERT_THAT_ERROR(
      split(R"({"r":["]","}{",{"[":"]"}],"s":"{["})", {"r"}, Small, Raw),
      Succeeded());
  EXPECT_EQ(Raw.Members.lookup("r"), R"(["]","}{",{"[":"]"}])");
  EXPECT_EQ(Small.getString("s"), "{[");
  EXPECT_THAT(elements(Raw.Members.lookup("r")),
              ElementsAre(R"("]")", R"("}{")", R"({"[":"]"})"));
}

TEST(JSONScannerTest, UnicodeEscapes) {
  json::Object Small;
  RawMembers Raw;
  ASSERT_THAT_ERROR(
      split(R"({"k\u0041":"\u0022","r":"\u005c"})", {"r"}, Small, Raw),
      Succeeded());
  EXPECT_EQ(Small.getString("kA"), "\"");
  EXPECT_EQ(Raw.Members.lookup("r"), R"("\u005c")");
}

TEST(JSONScannerTest, Numbers) {
  json::Object Small;
  RawMembers Raw;
  ASSERT_THAT_ERROR(
      split(R"({"n":-1.5e+3,"m":[-2,3E-2,0],"i":-7})", {"m"}, Small, Raw),
      Succeeded());
  EXPECT_EQ(Small.getNumber("n"), -1500.0);
  EXPECT_EQ(Small.getInteger("i"), -7);
  EXPECT_THAT(elements(Raw.Members.lookup("m")),
              ElementsAre("-2", "3E-2", "0"));
}

TEST(JSONScannerTest, TrailingBackslash) {
  EXPECT_THAT(splitError(R"({"a":"abc\)"),
              HasSubstr("invalid JSON at byte 10: unterminated string"));
  EXPECT_THAT(arrayError(R"(["\)"),
              HasSubstr("invalid JSON at byte 3: unterminated string"));
}

TEST(JSONScannerTest, TruncatedInput) {
  EXPECT_THAT(splitError(R"({"a":[1,2)", {"a"}),
              HasSubstr("unterminated array or object"));
  EXPECT_THAT(splitError(R"({"a":1,)"), HasSubstr("expected a value"));
  EXPECT_THAT(splitError(R"({"a":1)"), HasSubstr("expected '}'"));
  EXPECT_THAT(splitError(R"({"a")"), HasSubstr("expected ':'"));
  EXPECT_THAT(splitError(""),
              HasSubstr("invalid JSON at byte 0: expected '{'"));
  EXPECT_THAT(arrayError("[1,"), HasSubstr("expected a value"));
  EXPECT_THAT(arrayError("[1"), HasSubstr("expected ']'"));
}

TEST(JSONScannerTest, TrailingGarbage) {
  EXPECT_THAT(
      splitError(R"({"a":1} x)"),
      HasSubstr("invalid JSON at byte 8: expected the end of the text"));
  EXPECT_THAT(arrayError("[1]]"), HasSubstr("expected the end of the text"));
  EXPECT_EQ(splitError("{\"a\":1}\n \t\r"), "<success>");
}

TEST(JSONScannerTest, NulIsNotSpace) {
  // A NUL after the object is not white space.
  EXPECT_THAT(splitError(StringRef("{\"a\":1}\0", 8)),
              HasSubstr("expected the end of the text"));
  EXPECT_THAT(splitError(StringRef("{\0\"a\":1}", 8)),
              HasSubstr("expected an object key"));
  // Nor does it end a value: the value is parsed and found invalid.
  EXPECT_THAT(splitError(StringRef("{\"a\":1\0}", 8)),
              AllOf(HasSubstr("parsing the JSON value at byte 5"),
                    Not(HasSubstr("<success>"))));
  EXPECT_THAT(arrayError(StringRef("[1]\0", 4)),
              HasSubstr("expected the end of the text"));
}

TEST(JSONScannerTest, MismatchedBrackets) {
  EXPECT_THAT(splitError(R"({"a":[1}})", {"a"}),
              HasSubstr("invalid JSON at byte 7: expected ']'"));
  EXPECT_THAT(splitError(R"({"a":{"b":1]})", {"a"}), HasSubstr("expected '}'"));
  EXPECT_THAT(arrayError("[[1}]"), HasSubstr("expected ']'"));
}

TEST(JSONScannerTest, DuplicateKeysLastWins) {
  // As with llvm::json::parse.
  json::Object Small;
  RawMembers Raw;
  ASSERT_THAT_ERROR(
      split(R"({"a":1,"r":[1],"a":2,"r":[2]})", {"r"}, Small, Raw),
      Succeeded());
  EXPECT_EQ(Small.getInteger("a"), 2);
  EXPECT_EQ(Raw.Members.lookup("r"), "[2]");
  EXPECT_EQ(Small.size(), 1u);
  EXPECT_EQ(Raw.Members.size(), 1u);
}

TEST(JSONScannerTest, ReplacedDuplicatesAreChecked) {
  // As llvm::json::parse, which rejects these, the value a duplicate key
  // replaces is checked even if it is kept as text.
  EXPECT_THAT(splitError(R"({"r":[NOT JSON],"r":[]})", {"r"}),
              HasSubstr("parsing the JSON value at byte 5"));
  EXPECT_THAT(splitError("{\"r\":[\"\xff\xfe\"],\"r\":[]}", {"r"}),
              HasSubstr("parsing the JSON value at byte 5"));
  EXPECT_THAT(splitError(R"({"r":[1],"r":[2]})", {"r"}), "<success>");
}

TEST(JSONScannerTest, PrimitiveEndsAtQuoteOrBracket) {
  EXPECT_THAT(splitError(R"({"r":1"x","s":2})", {"r"}),
              HasSubstr("invalid JSON at byte 6: expected '}'"));
  EXPECT_THAT(splitError(R"({"r":1[2]})", {"r"}), HasSubstr("expected '}'"));
  EXPECT_THAT(arrayError(R"([1"x"])"), HasSubstr("expected ']'"));
  EXPECT_THAT(arrayError("[1{}]"), HasSubstr("expected ']'"));
}

TEST(JSONScannerTest, RawMembersWithoutBase) {
  // Members kept as text made by hand, with no document they are part of.
  json::Object Small;
  RawMembers Raw;
  Raw.Members["a"] = "[1, tru]";
  auto A = LazyArray::get(Small, Raw, "a");
  ASSERT_TRUE(A);
  llvm::Error Err = A->forEach(
      [](size_t, const json::Value &) { return llvm::Error::success(); });
  EXPECT_THAT(toString(std::move(Err)),
              HasSubstr("parsing the JSON value at byte 4"));
  EXPECT_THAT(toString(parseJSONSlice("[tru]", nullptr).takeError()),
              HasSubstr("parsing the JSON value at byte 0"));
}

TEST(JSONScannerTest, EmptyObjectsAndArrays) {
  json::Object Small;
  RawMembers Raw;
  ASSERT_THAT_ERROR(split(" { } ", {}, Small, Raw), Succeeded());
  EXPECT_TRUE(Small.empty());
  ASSERT_THAT_ERROR(split(R"({"a":[],"b":{},"c":[ ]})", {"a", "c"}, Small, Raw),
                    Succeeded());
  EXPECT_EQ(Raw.Members.lookup("a"), "[]");
  EXPECT_EQ(Raw.Members.lookup("c"), "[ ]");
  ASSERT_NE(Small.getObject("b"), nullptr);
  EXPECT_TRUE(elements("[]").empty());
  EXPECT_TRUE(elements(" [ ] ").empty());
  EXPECT_THAT(elements("[{},[],{\"a\":[{}]}]"),
              ElementsAre("{}", "[]", "{\"a\":[{}]}"));
}

TEST(JSONScannerTest, OffsetsCountFromTheDocument) {
  std::string Doc = R"({"pad":"xxxxxxxx","inner":{"a":[1}}})";
  StringRef Inner = StringRef(Doc).slice(Doc.find("{\"a\""), Doc.size() - 1);
  json::Object Small;
  RawMembers Raw;
  llvm::Error Err = scanJSONObject(Inner, {"a"}, Small, Raw, Doc.data());
  EXPECT_THAT(toString(std::move(Err)),
              HasSubstr(formatv("invalid JSON at byte {0}: expected ']'",
                                Doc.find("}}}"))
                            .str()));

  Doc = R"({"pad":"xx","inner":{"a":tru}})";
  Inner = StringRef(Doc).slice(Doc.find("{\"a\""), Doc.size() - 1);
  Err = scanJSONObject(Inner, {}, Small, Raw, Doc.data());
  EXPECT_THAT(
      toString(std::move(Err)),
      HasSubstr(formatv("parsing the JSON value at byte {0}", Doc.find("tru"))
                    .str()));
}

/// Prints \p Text parsed, compactly.
std::string printed(StringRef Text) {
  auto V = json::parse(Text);
  if (!V) {
    ADD_FAILURE() << toString(V.takeError());
    return "";
  }
  std::string Out;
  raw_string_ostream(Out) << *V;
  return Out;
}

TEST(JSONScannerTest, CanonicalTextIsWhatPrintingGives) {
  for (StringRef Text :
       {R"({})", R"([])", R"({"a":1,"b":[true,false,null],"c":{"@":3}})",
        R"(["x\"y\\z\tw\nv\rq"])", R"({"k":-9223372036854775808})",
        R"([18446744073709551615,0,-1])", "[\"\xc3\xa9\"]",
        R"({"":0,"A":1,"a":2,"b":{"x":[{}]}})"}) {
    EXPECT_TRUE(isCanonicalJSON(Text)) << Text.str();
    EXPECT_EQ(printed(Text), Text.str());
  }
  // Each of these prints differently, so it is not canonical.
  for (StringRef Text :
       {R"({ })", R"({"a": 1})", "[1,\n2]", R"({"b":1,"a":2})",
        R"({"a":1,"a":2})", R"([1e3])", R"([-0])", R"([01])",
        R"([18446744073709551616])", R"([-9223372036854775809])",
        R"(["\u0041"])", R"(["\/"])"}) {
    EXPECT_FALSE(isCanonicalJSON(Text)) << Text.str();
    EXPECT_NE(printed(Text), Text.str()) << Text.str();
  }
  // A key with an escape and a number not an integer may be canonical, but
  // are not taken to be: they are parsed and printed, which gives the same
  // text.
  for (StringRef Text : {R"({"\"":1})", R"([1.5])"}) {
    EXPECT_FALSE(isCanonicalJSON(Text)) << Text.str();
    EXPECT_EQ(printed(Text), Text.str());
  }
  // Nor are texts that are not JSON.
  for (StringRef Text : {"", "{", "[1,]", "{\"a\"}", "[tru]", "[\"\x01\"]",
                         "[\"\xff\"]", "[1] ", "{}{}"})
    EXPECT_FALSE(isCanonicalJSON(Text)) << Text.str();
}

class JSONScannerFileTest : public JSONFormatTest {};

TEST_F(JSONScannerFileTest, LargeTruncatedFileIsNotParsedWhole) {
  std::string Text = R"({"data":[)";
  while (Text.size() < (2u << 20))
    Text += R"({"x":[1,2,3]},)";
  auto Path = writeJSON(Text, "large.json");
  ASSERT_THAT_EXPECTED(Path, Succeeded());
  json::Object Root;
  RawMembers Raw;
  auto Buffer = readJSONObject(*Path, "Thing", {"data"}, Root, Raw);
  ASSERT_FALSE(Buffer);
  std::string Message = toString(Buffer.takeError());
  EXPECT_THAT(Message, AllOf(HasSubstr("reading Thing"),
                             HasSubstr("unterminated array or object")));
}

TEST_F(JSONScannerFileTest, LargeLibrariesAreNotParsedWhole) {
  // The members of a library are read one at a time from the text, as the
  // tables and summaries of a TU summary are.
  for (StringRef Type :
       {"StaticLibrary", "MultiArchStaticLibrary", "MultiArchSharedLibrary"}) {
    std::string Text = (R"({"type":")" + Type + R"(","members":[)").str();
    while (Text.size() < (2u << 20))
      Text += R"({"data":[{"x":[1,2,3]}]},)";
    auto Path = writeJSON(Text, (Type + ".json").str());
    ASSERT_THAT_EXPECTED(Path, Succeeded());
    JSONFormat Format;
    llvm::Error Err =
        Type == "StaticLibrary" ? Format.readStaticLibrary(*Path).takeError()
        : Type == "MultiArchStaticLibrary"
            ? Format.readMultiArchStaticLibrary(*Path).takeError()
            : Format.readMultiArchSharedLibrary(*Path).takeError();
    EXPECT_THAT(toString(std::move(Err)),
                HasSubstr("unterminated array or object"))
        << Type.str();
    EXPECT_THAT(toString(Format.readArtifactEncoding(*Path).takeError()),
                HasSubstr("unterminated array or object"))
        << Type.str();
  }
}

TEST_F(JSONScannerFileTest, LargeFileChecksReplacedDuplicates) {
  // Too large to be parsed whole: the scanner itself checks the value a
  // duplicate key replaces.
  std::string Text = R"({"data":[NOT JSON],"data":[)";
  while (Text.size() < (2u << 20))
    Text += R"({"x":[1,2,3]},)";
  Text += "{}]}";
  auto Path = writeJSON(Text, "duplicate.json");
  ASSERT_THAT_EXPECTED(Path, Succeeded());
  json::Object Root;
  RawMembers Raw;
  auto Buffer = readJSONObject(*Path, "Thing", {"data"}, Root, Raw);
  ASSERT_FALSE(Buffer);
  EXPECT_THAT(toString(Buffer.takeError()),
              HasSubstr("parsing the JSON value at byte 8"));
}

TEST_F(JSONScannerFileTest, LargeNonObjectFile) {
  std::string Text = "[";
  while (Text.size() < (2u << 20))
    Text += "1,";
  Text += "1]";
  auto Path = writeJSON(Text, "array.json");
  ASSERT_THAT_EXPECTED(Path, Succeeded());
  json::Object Root;
  RawMembers Raw;
  auto Buffer = readJSONObject(*Path, "Thing", {}, Root, Raw);
  ASSERT_FALSE(Buffer);
  EXPECT_THAT(toString(Buffer.takeError()),
              HasSubstr("failed to read Thing: expected JSON object"));
}

TEST_F(JSONScannerFileTest, SmallMalformedFileReportsParseError) {
  auto Path = writeJSON(R"({"data":[1,)", "small.json");
  ASSERT_THAT_EXPECTED(Path, Succeeded());
  json::Object Root;
  RawMembers Raw;
  auto Buffer = readJSONObject(*Path, "Thing", {"data"}, Root, Raw);
  ASSERT_FALSE(Buffer);
  // The error of llvm::json::parse, with line and column.
  EXPECT_THAT(toString(Buffer.takeError()), HasSubstr("[1:"));
}

TEST_F(JSONScannerFileTest, UnreadMembersOfAnArtifactAreChecked) {
  // Each artifact reader keeps some members as text; readArtifact and
  // readArtifactEncoding keep those of every artifact, and check the ones
  // the artifact read does not read.
  auto Check = [&](StringRef Name, StringRef Text, bool Encoding) {
    auto Path = writeJSON(Text, Name);
    ASSERT_THAT_EXPECTED(Path, Succeeded());
    JSONFormat Format;
    llvm::Error Err = Encoding ? Format.readArtifactEncoding(*Path).takeError()
                               : Format.readArtifact(*Path).takeError();
    // A parse error, which a small file reports as llvm::json::parse does.
    EXPECT_THAT(toString(std::move(Err)), HasSubstr("JSON value"))
        << Text.str();
  };
  Check("tu.json", R"({"results":[NOT JSON],"type":"TUSummary"})", false);
  Check("wpa.json", R"({"data":[NOT JSON],"type":"WPASuite"})", false);
  Check("tu-enc.json", R"({"results":[NOT JSON],"type":"TUSummary"})", true);
  Check("lib.json", R"({"data":[NOT JSON],"type":"StaticLibrary"})", true);
  Check("lu-enc.json", R"({"data":[NOT],"data":[],"type":"LUSummary"})", true);
}

} // namespace
