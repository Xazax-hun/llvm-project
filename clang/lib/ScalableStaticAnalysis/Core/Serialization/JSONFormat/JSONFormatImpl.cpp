//===- JSONFormatImpl.cpp -------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "JSONFormatImpl.h"

#include "clang/ScalableStaticAnalysis/Core/Serialization/SerializationFormatRegistry.h"
#include "llvm/Support/Registry.h"
#include "llvm/TargetParser/Triple.h"

using namespace clang;
using namespace ssaf;

LLVM_DEFINE_REGISTRY_EX(CLANG_ABI_EXPORT,
                        llvm::Registry<JSONFormat::FormatInfo>)
LLVM_DEFINE_REGISTRY_EX(
    CLANG_ABI_EXPORT, llvm::Registry<JSONFormat::AnalysisResultRegistry::Codec>)

static SerializationFormatRegistry::Add<JSONFormat>
    RegisterJSONFormat("json", "JSON serialization format");

namespace clang::ssaf {

// NOLINTNEXTLINE(misc-use-internal-linkage)
volatile int JSONFormatAnchorSource = 0;

//----------------------------------------------------------------------------
// JSON Reader and Writer
//----------------------------------------------------------------------------

static llvm::Expected<std::unique_ptr<llvm::MemoryBuffer>>
readJSONBuffer(llvm::StringRef Path) {
  if (!llvm::sys::fs::exists(Path)) {
    return ErrorBuilder::create(std::errc::no_such_file_or_directory,
                                ErrorMessages::FailedToReadFile, Path,
                                ErrorMessages::FileNotFound)
        .build();
  }

  if (llvm::sys::fs::is_directory(Path)) {
    return ErrorBuilder::create(std::errc::is_a_directory,
                                ErrorMessages::FailedToReadFile, Path,
                                ErrorMessages::FileIsDirectory)
        .build();
  }

  if (!Path.ends_with(JSONFormatFileExtension)) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadFile, Path,
                                llvm::formatv(ErrorMessages::FileIsNotJSON,
                                              JSONFormatFileExtension))
        .build();
  }

  auto BufferOrError = llvm::MemoryBuffer::getFile(Path, /*IsText=*/true);
  if (!BufferOrError) {
    const std::error_code EC = BufferOrError.getError();
    return ErrorBuilder::create(EC, ErrorMessages::FailedToReadFile, Path,
                                EC.message())
        .build();
  }

  return std::move(*BufferOrError);
}

llvm::Expected<Value> readJSON(llvm::StringRef Path) {
  auto Buffer = readJSONBuffer(Path);
  if (!Buffer)
    return Buffer.takeError();
  return llvm::json::parse((*Buffer)->getBuffer());
}

//----------------------------------------------------------------------------
// JSON Scanner
//----------------------------------------------------------------------------

namespace {

static bool isJSONSpace(char C) {
  return C == ' ' || C == '\t' || C == '\r' || C == '\n';
}

/// Finds where the JSON values in a text begin and end, without parsing
/// them. It checks only what it needs to find the ends; llvm::json::parse
/// checks the values when they are parsed.
class JSONScanner {
public:
  /// \p Text is part of the document that begins at \p Base, which errors
  /// count their offsets from.
  JSONScanner(llvm::StringRef Text, const char *Base)
      : Text(Text), Base(Base) {}

  void skipSpace() {
    while (Pos < Text.size() && isJSONSpace(Text[Pos]))
      ++Pos;
  }

  bool consume(char C) {
    skipSpace();
    if (Pos == Text.size() || Text[Pos] != C)
      return fail(llvm::formatv("expected '{0}'", C).str());
    ++Pos;
    return true;
  }

  /// Like \c consume, but not an error if the next character is not \p C.
  bool tryConsume(char C) {
    skipSpace();
    if (Pos == Text.size() || Text[Pos] != C)
      return false;
    ++Pos;
    return true;
  }

  bool atEnd() {
    skipSpace();
    return Pos == Text.size() || fail("expected the end of the text");
  }

  /// Skips the next value and returns its text, or std::nullopt if it is
  /// not one: if the text ends first, or brackets do not match.
  std::optional<llvm::StringRef> value() {
    skipSpace();
    size_t Begin = Pos;
    if (Pos == Text.size()) {
      fail("expected a value");
      return std::nullopt;
    }
    char C = Text[Pos];
    if (C == '"') {
      if (!skipString())
        return std::nullopt;
    } else if (C == '{' || C == '[') {
      llvm::SmallVector<char, 16> Closers;
      for (;;) {
        if (C == '{' || C == '[') {
          Closers.push_back(C == '{' ? '}' : ']');
        } else if (C == '}' || C == ']') {
          if (C != Closers.back()) {
            fail(llvm::formatv("expected '{0}'", Closers.back()).str());
            return std::nullopt;
          }
          Closers.pop_back();
          if (Closers.empty()) {
            ++Pos;
            break;
          }
        } else if (C == '"') {
          if (!skipString())
            return std::nullopt;
          if (Pos == Text.size()) {
            fail("unterminated array or object");
            return std::nullopt;
          }
          C = Text[Pos];
          continue;
        }
        if (++Pos == Text.size()) {
          fail("unterminated array or object");
          return std::nullopt;
        }
        C = Text[Pos];
      }
    } else {
      while (Pos < Text.size() && !isJSONSpace(Text[Pos]) &&
             !llvm::StringRef(",:[]{}\"").contains(Text[Pos]))
        ++Pos;
      if (Pos == Begin) {
        fail("expected a value");
        return std::nullopt;
      }
    }
    return Text.slice(Begin, Pos);
  }

  /// The offset in the document of where the scanner is.
  size_t offset() const { return Text.data() - Base + Pos; }

  /// The error of the last failure.
  llvm::Error error() const {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                "invalid JSON at byte {0}: {1}", offset(),
                                Reason)
        .build();
  }

private:
  bool fail(std::string Why) {
    Reason = std::move(Why);
    return false;
  }

  bool skipString() {
    for (++Pos; Pos < Text.size(); ++Pos) {
      if (Text[Pos] == '\\') {
        if (++Pos == Text.size())
          break;
      } else if (Text[Pos] == '"') {
        ++Pos;
        return true;
      }
    }
    return fail("unterminated string");
  }

  llvm::StringRef Text;
  const char *Base;
  size_t Pos = 0;
  std::string Reason;
};

} // namespace

llvm::Expected<Value> parseJSONSlice(llvm::StringRef Text, const char *Base) {
  auto V = llvm::json::parse(Text);
  if (!V) {
    return ErrorBuilder::wrap(V.takeError())
        .context("parsing the JSON value at byte {0}",
                 Base ? Text.data() - Base : 0)
        .build();
  }
  return V;
}

namespace {

/// Checks whether a text is exactly what printing its JSON value compactly
/// gives (see llvm::json::OStream::value). It answers no to some texts that
/// are, which are then parsed and printed: it accepts only the escapes
/// printing writes for printable characters and white space, and only
/// integers.
class CanonicalJSONChecker {
public:
  explicit CanonicalJSONChecker(llvm::StringRef Text) : Text(Text) {}

  bool check() { return value() && Pos == Text.size(); }

private:
  bool eat(char C) {
    if (Pos == Text.size() || Text[Pos] != C)
      return false;
    ++Pos;
    return true;
  }

  bool value() {
    if (Pos == Text.size())
      return false;
    switch (Text[Pos]) {
    case '{': {
      ++Pos;
      if (eat('}'))
        return true;
      std::optional<llvm::StringRef> Previous;
      do {
        llvm::StringRef Key;
        if (!string(&Key))
          return false;
        // Printing sorts the keys; a duplicate is printed once.
        if (Previous && !(*Previous < Key))
          return false;
        Previous = Key;
        if (!eat(':') || !value())
          return false;
      } while (eat(','));
      return eat('}');
    }
    case '[':
      ++Pos;
      if (eat(']'))
        return true;
      do {
        if (!value())
          return false;
      } while (eat(','));
      return eat(']');
    case '"':
      return string(nullptr);
    case 't':
      return literal("true");
    case 'f':
      return literal("false");
    case 'n':
      return literal("null");
    default:
      return number();
    }
  }

  bool literal(llvm::StringRef L) {
    if (!Text.substr(Pos).starts_with(L))
      return false;
    Pos += L.size();
    return true;
  }

  /// A string; \p Key, if not null, is set to its text, which must have no
  /// escapes, as it is compared with other keys.
  bool string(llvm::StringRef *Key) {
    if (!eat('"'))
      return false;
    size_t Begin = Pos;
    bool ASCII = true;
    for (; Pos < Text.size(); ++Pos) {
      unsigned char C = Text[Pos];
      if (C == '"')
        break;
      if (C < 0x20)
        return false;
      if (C >= 0x80)
        ASCII = false;
      if (C == '\\') {
        if (Key || ++Pos == Text.size() ||
            !llvm::StringRef("\"\\tnr").contains(Text[Pos]))
          return false;
      }
    }
    if (Pos == Text.size())
      return false;
    llvm::StringRef Content = Text.slice(Begin, Pos++);
    if (!ASCII && !llvm::json::isUTF8(Content))
      return false;
    if (Key)
      *Key = Content;
    return true;
  }

  /// An integer, written as printing an int64_t or a uint64_t does.
  bool number() {
    size_t Begin = Pos;
    bool Negative = eat('-');
    size_t Digits = Pos;
    while (Pos < Text.size() && llvm::isDigit(Text[Pos]))
      ++Pos;
    llvm::StringRef Number = Text.slice(Begin, Pos);
    if (Pos == Digits || (Text[Digits] == '0' && Pos - Digits > 1))
      return false;
    if (Negative) {
      int64_t I;
      return Number != "-0" && !Number.getAsInteger(10, I);
    }
    uint64_t U;
    return !Number.getAsInteger(10, U);
  }

  llvm::StringRef Text;
  size_t Pos = 0;
};

} // namespace

bool isCanonicalJSON(llvm::StringRef Text) {
  return CanonicalJSONChecker(Text).check();
}

llvm::Error scanJSONObject(llvm::StringRef Text,
                           llvm::ArrayRef<llvm::StringRef> RawKeys,
                           Object &Small, RawMembers &Raw, const char *Base) {
  if (!Base)
    Base = Text.data();
  Raw.Base = Base;
  JSONScanner S(Text, Base);
  if (!S.consume('{'))
    return S.error();
  if (!S.tryConsume('}')) {
    do {
      std::optional<llvm::StringRef> KeyText = S.value();
      if (!KeyText)
        return S.error();
      if (!KeyText->starts_with("\"")) {
        return ErrorBuilder::create(std::errc::invalid_argument,
                                    "invalid JSON at byte {0}: expected an "
                                    "object key",
                                    KeyText->data() - Base)
            .build();
      }
      auto Key = parseJSONSlice(*KeyText, Base);
      if (!Key)
        return Key.takeError();
      if (!S.consume(':'))
        return S.error();
      std::optional<llvm::StringRef> ValueText = S.value();
      if (!ValueText)
        return S.error();
      // As llvm::json::parse does, the last of duplicate keys wins, and the
      // values it replaces must be valid too.
      llvm::StringRef KeyStr = *Key->getAsString();
      if (llvm::is_contained(RawKeys, KeyStr)) {
        auto [It, Inserted] = Raw.Members.try_emplace(KeyStr, *ValueText);
        if (!Inserted) {
          if (auto Replaced = parseJSONSlice(It->second, Base); !Replaced)
            return Replaced.takeError();
          It->second = *ValueText;
        }
        continue;
      }
      auto V = parseJSONSlice(*ValueText, Base);
      if (!V)
        return V.takeError();
      // An ObjectKey made from a StringRef does not own it.
      Small[KeyStr.str()] = std::move(*V);
    } while (S.tryConsume(','));
    if (!S.consume('}'))
      return S.error();
  }
  if (!S.atEnd())
    return S.error();
  return llvm::Error::success();
}

llvm::Error checkUnreadMembers(const RawMembers &Raw,
                               llvm::ArrayRef<llvm::StringRef> Read) {
  for (const auto &Member : Raw.Members)
    if (!llvm::is_contained(Read, Member.getKey()))
      if (auto V = parseJSONSlice(Member.getValue(), Raw.Base); !V)
        return V.takeError();
  return llvm::Error::success();
}

/// The largest file whose errors readJSONObject reports as llvm::json::parse
/// does. Parsing a larger one whole would take many times its size.
static constexpr size_t MaxWholeParseSize = 1 << 20;

llvm::Expected<std::unique_ptr<llvm::MemoryBuffer>>
readJSONObject(llvm::StringRef Path, llvm::StringRef Desc,
               llvm::ArrayRef<llvm::StringRef> RawKeys, Object &Root,
               RawMembers &Raw) {
  auto Buffer = readJSONBuffer(Path);
  if (!Buffer)
    return Buffer.takeError();
  llvm::StringRef Text = (*Buffer)->getBuffer();
  llvm::Error ScanErr = scanJSONObject(Text, RawKeys, Root, Raw, Text.data());
  if (!ScanErr)
    return std::move(*Buffer);

  if (Text.size() > MaxWholeParseSize) {
    if (!Text.ltrim(" \t\r\n").starts_with("{")) {
      llvm::consumeError(std::move(ScanErr));
      return ErrorBuilder::create(std::errc::invalid_argument,
                                  ErrorMessages::FailedToReadObject, Desc,
                                  "object")
          .build();
    }
    return ErrorBuilder::wrap(std::move(ScanErr))
        .context("reading {0}", Desc)
        .build();
  }

  // Not a well-formed object: parse it whole for the error to report.
  llvm::consumeError(std::move(ScanErr));
  Root.clear();
  Raw = RawMembers();
  auto Parsed = llvm::json::parse(Text);
  if (!Parsed)
    return Parsed.takeError();
  Object *RootPtr = Parsed->getAsObject();
  if (!RootPtr) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObject, Desc,
                                "object")
        .build();
  }
  Root = std::move(*RootPtr);
  return std::move(*Buffer);
}

llvm::Error JSONFormat::LazyArray::forEach(
    llvm::function_ref<llvm::Error(size_t, const Value &)> F) const {
  if (Parsed) {
    for (const auto &[Index, Element] : llvm::enumerate(*Parsed))
      if (auto Err = F(Index, Element))
        return Err;
    return llvm::Error::success();
  }
  return forEachJSONArrayElementText(
      Text, Base,
      [&](size_t Index, llvm::StringRef ElementText) -> llvm::Error {
        auto Element = parseJSONSlice(ElementText, Base);
        if (!Element)
          return Element.takeError();
        return F(Index, *Element);
      });
}

llvm::Error JSONFormat::LazyArray::forEachObject(
    llvm::StringRef Desc, llvm::ArrayRef<llvm::StringRef> RawKeys,
    llvm::function_ref<llvm::Error(size_t, const Object &, const RawMembers &)>
        F) const {
  auto NotObject = [&](size_t Index) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtIndex, Desc,
                                Index, "object")
        .build();
  };

  if (Parsed) {
    const RawMembers NoRaw;
    for (const auto &[Index, Element] : llvm::enumerate(*Parsed)) {
      const Object *Obj = Element.getAsObject();
      if (!Obj)
        return NotObject(Index);
      if (auto Err = F(Index, *Obj, NoRaw))
        return Err;
    }
    return llvm::Error::success();
  }

  return forEachJSONArrayElementText(
      Text, Base,
      [&](size_t Index, llvm::StringRef ElementText) -> llvm::Error {
        if (!ElementText.starts_with("{"))
          return NotObject(Index);
        Object Small;
        RawMembers Raw;
        if (auto Err = scanJSONObject(ElementText, RawKeys, Small, Raw, Base)) {
          return ErrorBuilder::wrap(std::move(Err))
              .context(ErrorMessages::ReadingFromIndex, Desc, Index)
              .build();
        }
        return F(Index, Small, Raw);
      });
}

llvm::Error forEachJSONArrayElementText(
    llvm::StringRef Text, const char *Base,
    llvm::function_ref<llvm::Error(size_t, llvm::StringRef)> F) {
  JSONScanner S(Text, Base ? Base : Text.data());
  if (!S.consume('['))
    return S.error();
  if (S.tryConsume(']'))
    return S.atEnd() ? llvm::Error::success() : S.error();
  size_t Index = 0;
  do {
    std::optional<llvm::StringRef> ElementText = S.value();
    if (!ElementText)
      return S.error();
    if (auto Err = F(Index, *ElementText))
      return Err;
    ++Index;
  } while (S.tryConsume(','));
  if (!S.consume(']') || !S.atEnd())
    return S.error();
  return llvm::Error::success();
}

std::optional<JSONFormat::LazyArray>
JSONFormat::LazyArray::get(const Object &Small, const RawMembers &Raw,
                           llvm::StringRef Key) {
  auto It = Raw.Members.find(Key);
  if (It != Raw.Members.end()) {
    if (!It->second.starts_with("["))
      return std::nullopt;
    return LazyArray(It->second, Raw.Base ? Raw.Base : It->second.data());
  }
  if (const Array *A = Small.getArray(Key))
    return LazyArray(*A);
  return std::nullopt;
}

llvm::Error
writeJSON(llvm::StringRef Path, bool Pretty,
          llvm::function_ref<llvm::Error(llvm::json::OStream &)> Emit) {
  if (llvm::sys::fs::exists(Path)) {
    return ErrorBuilder::create(std::errc::file_exists,
                                ErrorMessages::FailedToWriteFile, Path,
                                ErrorMessages::FileExists)
        .build();
  }

  llvm::StringRef Dir = llvm::sys::path::parent_path(Path);
  if (!Dir.empty() && !llvm::sys::fs::is_directory(Dir)) {
    return ErrorBuilder::create(std::errc::no_such_file_or_directory,
                                ErrorMessages::FailedToWriteFile, Path,
                                ErrorMessages::ParentDirectoryNotFound)
        .build();
  }

  if (!Path.ends_with(JSONFormatFileExtension)) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToWriteFile, Path,
                                llvm::formatv(ErrorMessages::FileIsNotJSON,
                                              JSONFormatFileExtension))
        .build();
  }

  std::error_code EC;
  llvm::raw_fd_ostream OutStream(Path, EC, llvm::sys::fs::OF_Text);

  if (EC) {
    return ErrorBuilder::create(EC, ErrorMessages::FailedToWriteFile, Path,
                                EC.message())
        .build();
  }

  llvm::Error EmitError = [&] {
    llvm::json::OStream J(OutStream, Pretty ? 2 : 0);
    return Emit(J);
  }();
  OutStream << '\n';
  OutStream.close();

  // This path handles post-write stream errors (e.g. ENOSPC after buffered
  // writes). It is difficult to exercise in unit tests so it is intentionally
  // left without test coverage.
  if (OutStream.has_error()) {
    EC = OutStream.error();
    OutStream.clear_error();
  }

  if (EmitError || EC) {
    // Do not leave a truncated document behind.
    llvm::sys::fs::remove(Path);
    if (EmitError) {
      return EmitError;
    }
    return ErrorBuilder::create(EC, ErrorMessages::FailedToWriteFile, Path,
                                EC.message())
        .build();
  }

  return llvm::Error::success();
}

//----------------------------------------------------------------------------
// JSONFormat Static Methods
//----------------------------------------------------------------------------

std::map<SummaryName, JSONFormat::FormatInfo> JSONFormat::initFormatInfos() {
  std::map<SummaryName, FormatInfo> FormatInfos;
  for (const auto &FormatInfoEntry : llvm::Registry<FormatInfo>::entries()) {
    std::unique_ptr<FormatInfo> Info = FormatInfoEntry.instantiate();
    bool Inserted = FormatInfos.try_emplace(Info->ForSummary, *Info).second;
    if (!Inserted) {
      llvm::report_fatal_error(
          "FormatInfo is already registered for summary: " +
          Info->ForSummary.str());
    }
  }
  return FormatInfos;
}

void JSONFormat::forEachRegisteredAnalysis(
    llvm::function_ref<void(llvm::StringRef, llvm::StringRef)> Callback) const {
  for (const auto &Entry : llvm::Registry<FormatInfo>::entries())
    Callback(Entry.getName(), Entry.getDesc());
}

//----------------------------------------------------------------------------
// SummaryName
//----------------------------------------------------------------------------

SummaryName summaryNameFromJSON(llvm::StringRef SummaryNameStr) {
  return SummaryName(SummaryNameStr.str());
}

llvm::StringRef summaryNameToJSON(const SummaryName &SN) { return SN.str(); }

//----------------------------------------------------------------------------
// Summary Type field
//----------------------------------------------------------------------------

llvm::Expected<llvm::StringRef> readSummaryType(const Object &RootObject) {
  std::optional<llvm::StringRef> OptType = RootObject.getString(JSONTypeKey);
  if (!OptType) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "summary type", JSONTypeKey, "string")
        .build();
  }
  return *OptType;
}

llvm::Error checkSummaryType(const Object &RootObject,
                             llvm::StringRef ExpectedType) {
  auto ExpectedActual = readSummaryType(RootObject);
  if (!ExpectedActual) {
    return ExpectedActual.takeError();
  }
  if (*ExpectedActual != ExpectedType) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::MismatchedSummaryType,
                                ExpectedType, JSONTypeKey, *ExpectedActual)
        .build();
  }
  return llvm::Error::success();
}

//----------------------------------------------------------------------------
// AnalysisName
//----------------------------------------------------------------------------

AnalysisName analysisNameFromJSON(llvm::StringRef AnalysisNameStr) {
  return AnalysisName(AnalysisNameStr.str());
}

llvm::StringRef analysisNameToJSON(const AnalysisName &AN) { return AN.str(); }

//----------------------------------------------------------------------------
// EntityId
//----------------------------------------------------------------------------

EntityId JSONFormat::entityIdFromJSON(const uint64_t EntityIdIndex) const {
  return makeEntityId(static_cast<size_t>(EntityIdIndex));
}

uint64_t JSONFormat::entityIdToJSON(EntityId EI) const {
  return static_cast<uint64_t>(getIndex(EI));
}

llvm::Expected<EntityId>
JSONFormat::entityIdFromJSONObject(const Object &EntityIdObject) {
  if (EntityIdObject.size() != 1) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadEntityIdObject,
                                JSONEntityIdKey)
        .build();
  }

  const llvm::json::Value *AtVal = EntityIdObject.get(JSONEntityIdKey);
  if (!AtVal) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadEntityIdObject,
                                JSONEntityIdKey)
        .build();
  }

  std::optional<uint64_t> OptEntityIdIndex = AtVal->getAsUINT64();
  if (!OptEntityIdIndex) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadEntityIdObject,
                                JSONEntityIdKey)
        .build();
  }

  return makeEntityId(static_cast<size_t>(*OptEntityIdIndex));
}

Object JSONFormat::entityIdToJSONObject(EntityId EI) {
  Object Result;
  Result[JSONEntityIdKey] = static_cast<uint64_t>(getIndex(EI));
  return Result;
}

//----------------------------------------------------------------------------
// BuildNamespaceKind
//----------------------------------------------------------------------------

llvm::Expected<BuildNamespaceKind>
buildNamespaceKindFromJSON(llvm::StringRef BuildNamespaceKindStr) {
  auto OptBuildNamespaceKind =
      buildNamespaceKindFromString(BuildNamespaceKindStr);
  if (!OptBuildNamespaceKind) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::InvalidBuildNamespaceKind,
                                BuildNamespaceKindStr)
        .build();
  }
  return *OptBuildNamespaceKind;
}

// Provided for consistency with respect to rest of the codebase.
llvm::StringRef buildNamespaceKindToJSON(BuildNamespaceKind BNK) {
  return buildNamespaceKindToString(BNK);
}

//----------------------------------------------------------------------------
// BuildNamespace
//----------------------------------------------------------------------------

llvm::Expected<BuildNamespace>
JSONFormat::buildNamespaceFromJSON(const Object &BuildNamespaceObject) const {
  auto OptBuildNamespaceKindStr = BuildNamespaceObject.getString("kind");
  if (!OptBuildNamespaceKindStr) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "BuildNamespaceKind", "kind", "string")
        .build();
  }

  auto ExpectedKind = buildNamespaceKindFromJSON(*OptBuildNamespaceKindStr);
  if (!ExpectedKind) {
    return ErrorBuilder::wrap(ExpectedKind.takeError())
        .context(ErrorMessages::ReadingFromField, "BuildNamespaceKind", "kind")
        .build();
  }

  auto OptNameStr = BuildNamespaceObject.getString("name");
  if (!OptNameStr) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "BuildNamespaceName", "name", "string")
        .build();
  }

  return {BuildNamespace(*ExpectedKind, *OptNameStr)};
}

Object JSONFormat::buildNamespaceToJSON(const BuildNamespace &BN) const {
  Object Result;
  Result["kind"] = buildNamespaceKindToJSON(getKind(BN));
  Result["name"] = getName(BN);
  return Result;
}

//----------------------------------------------------------------------------
// NestedBuildNamespace
//----------------------------------------------------------------------------

llvm::Expected<NestedBuildNamespace> JSONFormat::nestedBuildNamespaceFromJSON(
    const Array &NestedBuildNamespaceArray) const {
  std::vector<BuildNamespace> Namespaces;

  size_t NamespaceCount = NestedBuildNamespaceArray.size();
  Namespaces.reserve(NamespaceCount);

  for (const auto &[Index, BuildNamespaceValue] :
       llvm::enumerate(NestedBuildNamespaceArray)) {
    const Object *BuildNamespaceObject = BuildNamespaceValue.getAsObject();
    if (!BuildNamespaceObject) {
      return ErrorBuilder::create(std::errc::invalid_argument,
                                  ErrorMessages::FailedToReadObjectAtIndex,
                                  "BuildNamespace", Index, "object")
          .build();
    }

    auto ExpectedBuildNamespace = buildNamespaceFromJSON(*BuildNamespaceObject);
    if (!ExpectedBuildNamespace) {
      return ErrorBuilder::wrap(ExpectedBuildNamespace.takeError())
          .context(ErrorMessages::ReadingFromIndex, "BuildNamespace", Index)
          .build();
    }

    Namespaces.push_back(std::move(*ExpectedBuildNamespace));
  }

  return NestedBuildNamespace(std::move(Namespaces));
}

Array JSONFormat::nestedBuildNamespaceToJSON(
    const NestedBuildNamespace &NBN) const {
  Array Result;
  const auto &Namespaces = getNamespaces(NBN);
  Result.reserve(Namespaces.size());

  for (const auto &BN : Namespaces) {
    Result.push_back(buildNamespaceToJSON(BN));
  }

  return Result;
}

//----------------------------------------------------------------------------
// EntityName
//----------------------------------------------------------------------------

/// Reads "usr" and "suffix" fields from an EntityName JSON object.
/// Shared core logic for both TU and LU entity name deserialization.
static llvm::Expected<std::pair<llvm::StringRef, llvm::StringRef>>
entityNameCoreFromJSON(const Object &EntityNameObject) {
  const auto OptUSR = EntityNameObject.getString("usr");
  if (!OptUSR) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField, "USR",
                                "usr", "string")
        .build();
  }

  const auto OptSuffix = EntityNameObject.getString("suffix");
  if (!OptSuffix) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "Suffix", "suffix", "string")
        .build();
  }

  return std::make_pair(*OptUSR, *OptSuffix);
}

llvm::Expected<EntityName>
JSONFormat::tuEntityNameFromJSON(const Object &EntityNameObject) const {
  auto ExpectedCore = entityNameCoreFromJSON(EntityNameObject);
  if (!ExpectedCore)
    return ExpectedCore.takeError();

  auto [USR, Suffix] = *ExpectedCore;
  return EntityName{USR, Suffix, NestedBuildNamespace()};
}

Object JSONFormat::tuEntityNameToJSON(const EntityName &EN) const {
  Object Result;
  Result["usr"] = getUSR(EN);
  Result["suffix"] = getSuffix(EN);
  return Result;
}

llvm::Expected<EntityName>
JSONFormat::luEntityNameFromJSON(const Object &EntityNameObject) const {
  auto ExpectedCore = entityNameCoreFromJSON(EntityNameObject);
  if (!ExpectedCore)
    return ExpectedCore.takeError();

  auto [USR, Suffix] = *ExpectedCore;

  const Array *OptNamespaceArray = EntityNameObject.getArray("namespace");
  if (!OptNamespaceArray) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "NestedBuildNamespace", "namespace", "array")
        .build();
  }

  auto ExpectedNamespace = nestedBuildNamespaceFromJSON(*OptNamespaceArray);
  if (!ExpectedNamespace) {
    return ErrorBuilder::wrap(ExpectedNamespace.takeError())
        .context(ErrorMessages::ReadingFromField, "NestedBuildNamespace",
                 "namespace")
        .build();
  }

  return EntityName{USR, Suffix, std::move(*ExpectedNamespace)};
}

Object JSONFormat::luEntityNameToJSON(const EntityName &EN) const {
  Object Result;
  Result["usr"] = getUSR(EN);
  Result["suffix"] = getSuffix(EN);
  Result["namespace"] = nestedBuildNamespaceToJSON(getNamespace(EN));
  return Result;
}

//----------------------------------------------------------------------------
// EntityLinkageType
//----------------------------------------------------------------------------

llvm::Expected<EntityLinkageType>
entityLinkageTypeFromJSON(llvm::StringRef EntityLinkageTypeStr) {
  auto OptEntityLinkageType = entityLinkageTypeFromString(EntityLinkageTypeStr);
  if (!OptEntityLinkageType) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::InvalidEntityLinkageType,
                                EntityLinkageTypeStr)
        .build();
  }
  return *OptEntityLinkageType;
}

// Provided for consistency with respect to rest of the codebase.
llvm::StringRef entityLinkageTypeToJSON(EntityLinkageType LT) {
  return entityLinkageTypeToString(LT);
}

//----------------------------------------------------------------------------
// TargetTriple
//----------------------------------------------------------------------------

llvm::Error validateNormalizedTargetTriple(llvm::StringRef Triple) {
  std::string Normalized = llvm::Triple::normalize(Triple);
  if (Normalized != Triple) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::TargetTripleNotNormalized,
                                Triple, Normalized)
        .build();
  }
  return llvm::Error::success();
}

//----------------------------------------------------------------------------
// EntityLinkage
//----------------------------------------------------------------------------

llvm::Expected<EntityLinkage>
JSONFormat::entityLinkageFromJSON(const Object &EntityLinkageObject) const {
  auto OptLinkageStr = EntityLinkageObject.getString("type");
  if (!OptLinkageStr) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "EntityLinkageType", "type", "string")
        .build();
  }

  auto ExpectedLinkageType = entityLinkageTypeFromJSON(*OptLinkageStr);
  if (!ExpectedLinkageType) {
    return ErrorBuilder::wrap(ExpectedLinkageType.takeError())
        .context(ErrorMessages::ReadingFromField, "EntityLinkageType", "type")
        .build();
  }

  return EntityLinkage(*ExpectedLinkageType);
}

Object JSONFormat::entityLinkageToJSON(const EntityLinkage &EL) const {
  Object Result;
  Result["type"] = entityLinkageTypeToJSON(getLinkage(EL));
  return Result;
}

//----------------------------------------------------------------------------
// EntityIdTableEntry
//----------------------------------------------------------------------------

/// Shared logic for reading the "id" field from an EntityIdTableEntry object.
static llvm::Expected<EntityId>
entityIdTableEntryIdFromJSON(const Object &EntityIdTableEntryObject,
                             llvm::function_ref<EntityId(uint64_t)> MakeId) {
  const Value *EntityIdIntValue = EntityIdTableEntryObject.get("id");
  if (!EntityIdIntValue) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "EntityId", "id",
                                "number (unsigned 64-bit integer)")
        .build();
  }

  const std::optional<uint64_t> OptEntityIdInt =
      EntityIdIntValue->getAsUINT64();
  if (!OptEntityIdInt) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "EntityId", "id",
                                "number (unsigned 64-bit integer)")
        .build();
  }

  return MakeId(*OptEntityIdInt);
}

llvm::Expected<std::pair<EntityName, EntityId>>
JSONFormat::tuEntityIdTableEntryFromJSON(
    const Object &EntityIdTableEntryObject) const {

  const Object *OptEntityNameObject =
      EntityIdTableEntryObject.getObject("name");
  if (!OptEntityNameObject) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "EntityName", "name", "object")
        .build();
  }

  auto ExpectedEntityName = tuEntityNameFromJSON(*OptEntityNameObject);
  if (!ExpectedEntityName) {
    return ErrorBuilder::wrap(ExpectedEntityName.takeError())
        .context(ErrorMessages::ReadingFromField, "EntityName", "name")
        .build();
  }

  auto ExpectedId = entityIdTableEntryIdFromJSON(
      EntityIdTableEntryObject,
      [this](uint64_t V) { return entityIdFromJSON(V); });
  if (!ExpectedId)
    return ExpectedId.takeError();

  return std::make_pair(std::move(*ExpectedEntityName), std::move(*ExpectedId));
}

Object JSONFormat::tuEntityIdTableEntryToJSON(const EntityName &EN,
                                              EntityId EI) const {
  Object Entry;
  Entry["id"] = entityIdToJSON(EI);
  Entry["name"] = tuEntityNameToJSON(EN);
  return Entry;
}

llvm::Expected<std::pair<EntityName, EntityId>>
JSONFormat::luEntityIdTableEntryFromJSON(
    const Object &EntityIdTableEntryObject) const {

  const Object *OptEntityNameObject =
      EntityIdTableEntryObject.getObject("name");
  if (!OptEntityNameObject) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "EntityName", "name", "object")
        .build();
  }

  auto ExpectedEntityName = luEntityNameFromJSON(*OptEntityNameObject);
  if (!ExpectedEntityName) {
    return ErrorBuilder::wrap(ExpectedEntityName.takeError())
        .context(ErrorMessages::ReadingFromField, "EntityName", "name")
        .build();
  }

  auto ExpectedId = entityIdTableEntryIdFromJSON(
      EntityIdTableEntryObject,
      [this](uint64_t V) { return entityIdFromJSON(V); });
  if (!ExpectedId)
    return ExpectedId.takeError();

  return std::make_pair(std::move(*ExpectedEntityName), std::move(*ExpectedId));
}

Object JSONFormat::luEntityIdTableEntryToJSON(const EntityName &EN,
                                              EntityId EI) const {
  Object Entry;
  Entry["id"] = entityIdToJSON(EI);
  Entry["name"] = luEntityNameToJSON(EN);
  return Entry;
}

//----------------------------------------------------------------------------
// EntityIdTable
//----------------------------------------------------------------------------

/// Shared logic for deserializing an EntityIdTable from a JSON array.
/// \p EntryReader is called for each entry object to produce an
/// (EntityName, EntityId) pair.
static llvm::Expected<EntityIdTable> entityIdTableFromJSONImpl(
    const JSONFormat::LazyArray &EntityIdTableArray,
    llvm::function_ref<
        llvm::Expected<std::pair<EntityName, EntityId>>(const Object &)>
        EntryReader,
    llvm::function_ref<std::map<EntityName, EntityId> &(EntityIdTable &)>
        GetEntities) {
  EntityIdTable IdTable;
  std::map<EntityName, EntityId> &Entities = GetEntities(IdTable);

  auto Err = EntityIdTableArray.forEachObject(
      "EntityIdTable entry", {},
      [&](size_t Index, const Object &EntityIdTableEntryObject,
          const RawMembers &) -> llvm::Error {
        auto ExpectedEntityIdTableEntry = EntryReader(EntityIdTableEntryObject);
        if (!ExpectedEntityIdTableEntry) {
          return ErrorBuilder::wrap(ExpectedEntityIdTableEntry.takeError())
              .context(ErrorMessages::ReadingFromIndex, "EntityIdTable entry",
                       Index)
              .build();
        }

        auto [EntityIt, EntityInserted] =
            Entities.emplace(std::move(*ExpectedEntityIdTableEntry));
        if (!EntityInserted) {
          return ErrorBuilder::create(
                     std::errc::invalid_argument,
                     ErrorMessages::FailedInsertionOnDuplication,
                     "EntityIdTable entry", Index, EntityIt->second)
              .build();
        }
        return llvm::Error::success();
      });
  if (Err)
    return std::move(Err);

  return IdTable;
}

llvm::Expected<EntityIdTable>
JSONFormat::tuEntityIdTableFromJSON(const LazyArray &EntityIdTableArray) const {
  return entityIdTableFromJSONImpl(
      EntityIdTableArray,
      [this](const Object &O) { return tuEntityIdTableEntryFromJSON(O); },
      [](EntityIdTable &T) -> std::map<EntityName, EntityId> & {
        return getEntities(T);
      });
}

void JSONFormat::tuEntityIdTableToJSON(OStream &J,
                                       const EntityIdTable &IdTable) const {
  J.array([&] {
    for (const auto &[EntityName, EntityId] : getEntities(IdTable)) {
      J.value(tuEntityIdTableEntryToJSON(EntityName, EntityId));
    }
  });
}

llvm::Expected<EntityIdTable>
JSONFormat::luEntityIdTableFromJSON(const LazyArray &EntityIdTableArray) const {
  return entityIdTableFromJSONImpl(
      EntityIdTableArray,
      [this](const Object &O) { return luEntityIdTableEntryFromJSON(O); },
      [](EntityIdTable &T) -> std::map<EntityName, EntityId> & {
        return getEntities(T);
      });
}

void JSONFormat::luEntityIdTableToJSON(OStream &J,
                                       const EntityIdTable &IdTable) const {
  J.array([&] {
    for (const auto &[EntityName, EntityId] : getEntities(IdTable)) {
      J.value(luEntityIdTableEntryToJSON(EntityName, EntityId));
    }
  });
}

//----------------------------------------------------------------------------
// LinkageTableEntry
//----------------------------------------------------------------------------

llvm::Expected<std::pair<EntityId, EntityLinkage>>
JSONFormat::linkageTableEntryFromJSON(
    const Object &LinkageTableEntryObject) const {
  const Value *EntityIdIntValue = LinkageTableEntryObject.get("id");
  if (!EntityIdIntValue) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "EntityId", "id",
                                "number (unsigned 64-bit integer)")
        .build();
  }

  const std::optional<uint64_t> OptEntityIdInt =
      EntityIdIntValue->getAsUINT64();
  if (!OptEntityIdInt) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "EntityId", "id",
                                "number (unsigned 64-bit integer)")
        .build();
  }

  EntityId EI = entityIdFromJSON(*OptEntityIdInt);

  const Object *OptEntityLinkageObject =
      LinkageTableEntryObject.getObject("linkage");
  if (!OptEntityLinkageObject) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "EntityLinkage", "linkage", "object")
        .build();
  }

  auto ExpectedEntityLinkage = entityLinkageFromJSON(*OptEntityLinkageObject);
  if (!ExpectedEntityLinkage) {
    return ErrorBuilder::wrap(ExpectedEntityLinkage.takeError())
        .context(ErrorMessages::ReadingFromField, "EntityLinkage", "linkage")
        .build();
  }

  return std::make_pair(std::move(EI), std::move(*ExpectedEntityLinkage));
}

Object JSONFormat::linkageTableEntryToJSON(EntityId EI,
                                           const EntityLinkage &EL) const {
  Object Entry;
  Entry["id"] = entityIdToJSON(EI);
  Entry["linkage"] = entityLinkageToJSON(EL);
  return Entry;
}

//----------------------------------------------------------------------------
// LinkageTable
//----------------------------------------------------------------------------

// ExpectedIds is the set of EntityIds from the IdTable that must appear in the
// linkage table—no more, no fewer. It is taken by value because it is consumed
// during parsing: each successfully matched id is erased from the set, and any
// ids remaining at the end are reported as missing.
llvm::Expected<std::map<EntityId, EntityLinkage>>
JSONFormat::linkageTableFromJSON(const LazyArray &LinkageTableArray,
                                 std::set<EntityId> ExpectedIds) const {
  std::map<EntityId, EntityLinkage> LinkageTable;

  auto Err = LinkageTableArray.forEachObject(
      "LinkageTable entry", {},
      [&](size_t Index, const Object &LinkageTableEntryObject,
          const RawMembers &) -> llvm::Error {
        auto ExpectedLinkageTableEntry =
            linkageTableEntryFromJSON(LinkageTableEntryObject);
        if (!ExpectedLinkageTableEntry) {
          return ErrorBuilder::wrap(ExpectedLinkageTableEntry.takeError())
              .context(ErrorMessages::ReadingFromIndex, "LinkageTable entry",
                       Index)
              .build();
        }

        const EntityId EI = ExpectedLinkageTableEntry->first;

        auto [It, Inserted] =
            LinkageTable.insert(std::move(*ExpectedLinkageTableEntry));
        if (!Inserted) {
          return ErrorBuilder::create(
                     std::errc::invalid_argument,
                     ErrorMessages::FailedInsertionOnDuplication,
                     "LinkageTable entry", Index, It->first)
              .build();
        }

        if (ExpectedIds.erase(EI) == 0) {
          return ErrorBuilder::create(
                     std::errc::invalid_argument,
                     ErrorMessages::FailedToDeserializeLinkageTableExtraId, EI)
              .context(ErrorMessages::ReadingFromIndex, "LinkageTable entry",
                       Index)
              .build();
        }
        return llvm::Error::success();
      });
  if (Err)
    return std::move(Err);

  if (!ExpectedIds.empty()) {
    return ErrorBuilder::create(
               std::errc::invalid_argument,
               ErrorMessages::FailedToDeserializeLinkageTableMissingId,
               *ExpectedIds.begin())
        .build();
  }

  return LinkageTable;
}

void JSONFormat::linkageTableToJSON(
    OStream &J, const std::map<EntityId, EntityLinkage> &LinkageTable) const {
  J.array([&] {
    for (const auto &[EI, EL] : LinkageTable) {
      J.value(linkageTableEntryToJSON(EI, EL));
    }
  });
}

//----------------------------------------------------------------------------
// EntitySummary
//----------------------------------------------------------------------------

llvm::Expected<std::unique_ptr<EntitySummary>>
JSONFormat::entitySummaryFromJSON(const SummaryName &SN,
                                  const Object &EntitySummaryObject,
                                  EntityIdTable &IdTable) const {
  auto InfoIt = FormatInfos.find(SN);
  if (InfoIt == FormatInfos.end()) {
    return ErrorBuilder::create(
               std::errc::invalid_argument,
               ErrorMessages::FailedToDeserializeEntitySummaryNoFormatInfo, SN)
        .build();
  }

  const auto &InfoEntry = InfoIt->second;
  assert(InfoEntry.ForSummary == SN);

  return InfoEntry.Deserialize(EntitySummaryObject, IdTable,
                               entityIdFromJSONObject);
}

llvm::Expected<Object>
JSONFormat::entitySummaryToJSON(const SummaryName &SN,
                                const EntitySummary &ES) const {
  auto InfoIt = FormatInfos.find(SN);
  if (InfoIt == FormatInfos.end()) {
    return ErrorBuilder::create(
               std::errc::invalid_argument,
               ErrorMessages::FailedToSerializeEntitySummaryNoFormatInfo, SN)
        .build();
  }

  const auto &InfoEntry = InfoIt->second;
  assert(InfoEntry.ForSummary == SN);

  return InfoEntry.Serialize(ES, entityIdToJSONObject);
}

//----------------------------------------------------------------------------
// EntityDataMapEntry
//----------------------------------------------------------------------------

llvm::Expected<std::pair<EntityId, std::unique_ptr<EntitySummary>>>
JSONFormat::entityDataMapEntryFromJSON(const Object &EntityDataMapEntryObject,
                                       const SummaryName &SN,
                                       EntityIdTable &IdTable) const {

  const Value *EntityIdIntValue = EntityDataMapEntryObject.get("entity_id");
  if (!EntityIdIntValue) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "EntityId", "entity_id",
                                "number (unsigned 64-bit integer)")
        .build();
  }

  const std::optional<uint64_t> OptEntityIdInt =
      EntityIdIntValue->getAsUINT64();
  if (!OptEntityIdInt) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "EntityId", "entity_id",
                                "number (unsigned 64-bit integer)")
        .build();
  }

  EntityId EI = entityIdFromJSON(*OptEntityIdInt);

  const Object *OptEntitySummaryObject =
      EntityDataMapEntryObject.getObject("entity_summary");
  if (!OptEntitySummaryObject) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "EntitySummary", "entity_summary", "object")
        .build();
  }

  auto ExpectedEntitySummary =
      entitySummaryFromJSON(SN, *OptEntitySummaryObject, IdTable);
  if (!ExpectedEntitySummary) {
    return ErrorBuilder::wrap(ExpectedEntitySummary.takeError())
        .context(ErrorMessages::ReadingFromField, "EntitySummary",
                 "entity_summary")
        .build();
  }

  if (*ExpectedEntitySummary == nullptr) {
    return ErrorBuilder::create(
               std::errc::invalid_argument,
               ErrorMessages::FailedToDeserializeEntitySummaryMissingData, SN)
        .build();
  }

  auto ActualSN = (*ExpectedEntitySummary)->getSummaryName();
  if (SN != ActualSN) {
    return ErrorBuilder::create(
               std::errc::invalid_argument,
               ErrorMessages::
                   FailedToDeserializeEntitySummaryMismatchedSummaryName,
               SN, ActualSN)
        .build();
  }

  return std::make_pair(std::move(EI), std::move(*ExpectedEntitySummary));
}

llvm::Expected<Object> JSONFormat::entityDataMapEntryToJSON(
    const EntityId EI, const std::unique_ptr<EntitySummary> &EntitySummary,
    const SummaryName &SN) const {
  Object Entry;

  Entry["entity_id"] = entityIdToJSON(EI);

  if (!EntitySummary) {
    ErrorBuilder::fatal(
        ErrorMessages::FailedToSerializeEntitySummaryMissingData, SN);
  }

  const auto ActualSN = EntitySummary->getSummaryName();
  if (SN != ActualSN) {
    ErrorBuilder::fatal(
        ErrorMessages::FailedToSerializeEntitySummaryMismatchedSummaryName, SN,
        ActualSN);
  }

  auto ExpectedEntitySummaryObject = entitySummaryToJSON(SN, *EntitySummary);
  if (!ExpectedEntitySummaryObject) {
    return ErrorBuilder::wrap(ExpectedEntitySummaryObject.takeError())
        .context(ErrorMessages::WritingToField, "EntitySummary",
                 "entity_summary")
        .build();
  }

  Entry["entity_summary"] = std::move(*ExpectedEntitySummaryObject);

  return Entry;
}

//----------------------------------------------------------------------------
// EntityDataMap
//----------------------------------------------------------------------------

llvm::Expected<std::map<EntityId, std::unique_ptr<EntitySummary>>>
JSONFormat::entityDataMapFromJSON(const SummaryName &SN,
                                  const LazyArray &EntityDataArray,
                                  EntityIdTable &IdTable) const {
  std::map<EntityId, std::unique_ptr<EntitySummary>> EntityDataMap;

  auto Err = EntityDataArray.forEachObject(
      "EntitySummary entry", {},
      [&](size_t Index, const Object &EntityDataMapEntryObject,
          const RawMembers &) -> llvm::Error {
        auto ExpectedEntityDataMapEntry =
            entityDataMapEntryFromJSON(EntityDataMapEntryObject, SN, IdTable);
        if (!ExpectedEntityDataMapEntry) {
          return ErrorBuilder::wrap(ExpectedEntityDataMapEntry.takeError())
              .context(ErrorMessages::ReadingFromIndex, "EntitySummary entry",
                       Index)
              .build();
        }

        auto [DataIt, DataInserted] =
            EntityDataMap.insert(std::move(*ExpectedEntityDataMapEntry));
        if (!DataInserted) {
          return ErrorBuilder::create(
                     std::errc::invalid_argument,
                     ErrorMessages::FailedInsertionOnDuplication,
                     "EntitySummary entry", Index, DataIt->first)
              .build();
        }
        return llvm::Error::success();
      });
  if (Err)
    return std::move(Err);

  return std::move(EntityDataMap);
}

llvm::Error JSONFormat::entityDataMapToJSON(
    OStream &J, const SummaryName &SN,
    const std::map<EntityId, std::unique_ptr<EntitySummary>> &EntityDataMap)
    const {
  J.arrayBegin();

  for (const auto &[Index, EntityDataMapEntry] :
       llvm::enumerate(EntityDataMap)) {
    const auto &[EntityId, EntitySummary] = EntityDataMapEntry;

    // Only one entry is held as a JSON value at a time.
    auto ExpectedEntityDataMapEntryObject =
        entityDataMapEntryToJSON(EntityId, EntitySummary, SN);

    if (!ExpectedEntityDataMapEntryObject) {
      J.arrayEnd();
      return ErrorBuilder::wrap(ExpectedEntityDataMapEntryObject.takeError())
          .context(ErrorMessages::WritingToIndex, "EntitySummary entry", Index)
          .build();
    }

    J.value(std::move(*ExpectedEntityDataMapEntryObject));
  }

  J.arrayEnd();
  return llvm::Error::success();
}

//----------------------------------------------------------------------------
// SummaryDataMapEntry
//----------------------------------------------------------------------------

llvm::Expected<
    std::pair<SummaryName, std::map<EntityId, std::unique_ptr<EntitySummary>>>>
JSONFormat::summaryDataMapEntryFromJSON(const Object &SummaryDataMapEntryObject,
                                        const RawMembers &Raw,
                                        EntityIdTable &IdTable) const {

  std::optional<llvm::StringRef> OptSummaryNameStr =
      SummaryDataMapEntryObject.getString("summary_name");
  if (!OptSummaryNameStr) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "SummaryName", "summary_name", "string")
        .build();
  }

  SummaryName SN = summaryNameFromJSON(*OptSummaryNameStr);

  std::optional<LazyArray> OptEntityDataArray =
      LazyArray::get(SummaryDataMapEntryObject, Raw, "summary_data");
  if (!OptEntityDataArray) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "EntitySummary entries", "summary_data",
                                "array")
        .build();
  }

  auto ExpectedEntityDataMap =
      entityDataMapFromJSON(SN, *OptEntityDataArray, IdTable);
  if (!ExpectedEntityDataMap) {
    return ErrorBuilder::wrap(ExpectedEntityDataMap.takeError())
        .context(ErrorMessages::ReadingFromField, "EntitySummary entries",
                 "summary_data")
        .build();
  }

  return std::make_pair(std::move(SN), std::move(*ExpectedEntityDataMap));
}

llvm::Error JSONFormat::summaryDataMapEntryToJSON(
    OStream &J, const SummaryName &SN,
    const std::map<EntityId, std::unique_ptr<EntitySummary>> &SD) const {
  J.objectBegin();

  J.attributeBegin("summary_data");
  llvm::Error Err = entityDataMapToJSON(J, SN, SD);
  J.attributeEnd();
  if (Err) {
    J.objectEnd();
    return ErrorBuilder::wrap(std::move(Err))
        .context(ErrorMessages::WritingToField, "EntitySummary entries",
                 "summary_data")
        .build();
  }

  J.attribute("summary_name", summaryNameToJSON(SN));

  J.objectEnd();
  return llvm::Error::success();
}

//----------------------------------------------------------------------------
// SummaryDataMap
//----------------------------------------------------------------------------

llvm::Expected<
    std::map<SummaryName, std::map<EntityId, std::unique_ptr<EntitySummary>>>>
JSONFormat::summaryDataMapFromJSON(const LazyArray &SummaryDataArray,
                                   EntityIdTable &IdTable) const {
  std::map<SummaryName, std::map<EntityId, std::unique_ptr<EntitySummary>>>
      SummaryDataMap;

  auto Err = SummaryDataArray.forEachObject(
      "SummaryData entry", {"summary_data"},
      [&](size_t Index, const Object &SummaryDataMapEntryObject,
          const RawMembers &Raw) -> llvm::Error {
        auto ExpectedSummaryDataMapEntry = summaryDataMapEntryFromJSON(
            SummaryDataMapEntryObject, Raw, IdTable);
        if (!ExpectedSummaryDataMapEntry) {
          return ErrorBuilder::wrap(ExpectedSummaryDataMapEntry.takeError())
              .context(ErrorMessages::ReadingFromIndex, "SummaryData entry",
                       Index)
              .build();
        }

        auto [SummaryIt, SummaryInserted] =
            SummaryDataMap.emplace(std::move(*ExpectedSummaryDataMapEntry));
        if (!SummaryInserted) {
          return ErrorBuilder::create(
                     std::errc::invalid_argument,
                     ErrorMessages::FailedInsertionOnDuplication,
                     "SummaryData entry", Index, SummaryIt->first)
              .build();
        }
        return llvm::Error::success();
      });
  if (Err)
    return std::move(Err);

  return std::move(SummaryDataMap);
}

llvm::Error JSONFormat::summaryDataMapToJSON(
    OStream &J,
    const std::map<SummaryName,
                   std::map<EntityId, std::unique_ptr<EntitySummary>>>
        &SummaryDataMap) const {
  J.arrayBegin();

  for (const auto &[Index, SummaryDataMapEntry] :
       llvm::enumerate(SummaryDataMap)) {
    const auto &[SummaryName, DataMap] = SummaryDataMapEntry;

    if (auto Err = summaryDataMapEntryToJSON(J, SummaryName, DataMap)) {
      J.arrayEnd();
      return ErrorBuilder::wrap(std::move(Err))
          .context(ErrorMessages::WritingToIndex, "SummaryData entry", Index)
          .build();
    }
  }

  J.arrayEnd();
  return llvm::Error::success();
}

//----------------------------------------------------------------------------
// EncodingDataMapEntry
//----------------------------------------------------------------------------

/// Checks that \p Read reads each entity id object in \p V: each object with
/// the key JSONEntityIdKey.
static llvm::Error checkEntityIds(const Value &V,
                                  JSONFormat::EntityIdFromJSONFn Read);

static llvm::Error checkEntityIds(const Object &O,
                                  JSONFormat::EntityIdFromJSONFn Read) {
  if (O.get(JSONEntityIdKey))
    return Read(O).takeError();
  for (const auto &KV : O)
    if (auto Err = checkEntityIds(KV.second, Read))
      return Err;
  return llvm::Error::success();
}

static llvm::Error checkEntityIds(const Value &V,
                                  JSONFormat::EntityIdFromJSONFn Read) {
  if (const Object *O = V.getAsObject())
    return checkEntityIds(*O, Read);
  if (const Array *A = V.getAsArray())
    for (const Value &Element : *A)
      if (auto Err = checkEntityIds(Element, Read))
        return Err;
  return llvm::Error::success();
}

llvm::Expected<std::pair<EntityId, std::unique_ptr<EntitySummaryEncoding>>>
JSONFormat::encodingDataMapEntryFromJSON(const Object &EntityDataMapEntryObject,
                                         const RawMembers &Raw) const {
  const Value *EntityIdIntValue = EntityDataMapEntryObject.get("entity_id");
  if (!EntityIdIntValue) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "EntityId", "entity_id",
                                "number (unsigned 64-bit integer)")
        .build();
  }

  const std::optional<uint64_t> OptEntityIdInt =
      EntityIdIntValue->getAsUINT64();
  if (!OptEntityIdInt) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "EntityId", "entity_id",
                                "number (unsigned 64-bit integer)")
        .build();
  }

  EntityId EI = entityIdFromJSON(*OptEntityIdInt);

  auto NotObject = [] {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "EntitySummary", "entity_summary", "object")
        .build();
  };

  // A summary kept as text is kept as it is if it is already the compact
  // text that printing it gives, as in the files JSONFormat writes.
  const Object *Summary = EntityDataMapEntryObject.getObject("entity_summary");
  std::optional<Value> Parsed;
  auto RawIt = Raw.Members.find("entity_summary");
  if (RawIt != Raw.Members.end()) {
    llvm::StringRef Text = RawIt->second;
    if (!Text.starts_with("{"))
      return NotObject();
    if (isCanonicalJSON(Text)) {
      return std::make_pair(EI, std::unique_ptr<EntitySummaryEncoding>(
                                    new JSONEntitySummaryEncoding(Text.str())));
    }
    auto ExpectedParsed = parseJSONSlice(Text, Raw.Base);
    if (!ExpectedParsed)
      return ExpectedParsed.takeError();
    Parsed = std::move(*ExpectedParsed);
    Summary = Parsed->getAsObject();
  }
  if (!Summary)
    return NotObject();
  // Printed, an entity id such as 2.0, which reading a summary rejects,
  // would be an integer.
  if (auto Err = checkEntityIds(*Summary, &entityIdFromJSONObject))
    return std::move(Err);
  return std::make_pair(EI, std::unique_ptr<EntitySummaryEncoding>(
                                new JSONEntitySummaryEncoding(*Summary)));
}

void JSONFormat::encodingDataMapEntryToJSON(
    OStream &J, EntityId EI,
    const std::unique_ptr<EntitySummaryEncoding> &Encoding) const {
  // All EntitySummaryEncoding objects stored in a TUSummaryEncoding or
  // LUSummaryEncoding read by JSONFormat are JSONEntitySummaryEncoding
  // instances, since encodingDataMapEntryFromJSON is the only place that
  // creates them.
  auto *JSONEncoding = static_cast<JSONEntitySummaryEncoding *>(Encoding.get());

  J.object([&] {
    J.attribute("entity_id", entityIdToJSON(EI));
    // The stored text is compact; only indenting it needs a JSON value.
    if (PrettyPrint) {
      J.attribute("entity_summary", llvm::cantFail(JSONEncoding->parse()));
    } else {
      J.attributeBegin("entity_summary");
      J.rawValue(JSONEncoding->Text);
      J.attributeEnd();
    }
  });
}

//----------------------------------------------------------------------------
// EncodingDataMap
//----------------------------------------------------------------------------

llvm::Expected<std::map<EntityId, std::unique_ptr<EntitySummaryEncoding>>>
JSONFormat::encodingDataMapFromJSON(const LazyArray &EntityDataArray) const {
  std::map<EntityId, std::unique_ptr<EntitySummaryEncoding>> EncodingDataMap;

  auto Err = EntityDataArray.forEachObject(
      "EntitySummary entry", {"entity_summary"},
      [&](size_t Index, const Object &EntityDataMapEntryObject,
          const RawMembers &Raw) -> llvm::Error {
        auto ExpectedEntry =
            encodingDataMapEntryFromJSON(EntityDataMapEntryObject, Raw);
        if (!ExpectedEntry) {
          return ErrorBuilder::wrap(ExpectedEntry.takeError())
              .context(ErrorMessages::ReadingFromIndex, "EntitySummary entry",
                       Index)
              .build();
        }

        auto [DataIt, DataInserted] =
            EncodingDataMap.insert(std::move(*ExpectedEntry));
        if (!DataInserted) {
          return ErrorBuilder::create(
                     std::errc::invalid_argument,
                     ErrorMessages::FailedInsertionOnDuplication,
                     "EntitySummary entry", Index, DataIt->first)
              .build();
        }
        return llvm::Error::success();
      });
  if (Err)
    return std::move(Err);

  return std::move(EncodingDataMap);
}

void JSONFormat::encodingDataMapToJSON(
    OStream &J, const std::map<EntityId, std::unique_ptr<EntitySummaryEncoding>>
                    &EncodingDataMap) const {
  J.array([&] {
    for (const auto &[EI, Encoding] : EncodingDataMap) {
      encodingDataMapEntryToJSON(J, EI, Encoding);
    }
  });
}

//----------------------------------------------------------------------------
// EncodingSummaryDataMapEntry
//----------------------------------------------------------------------------

llvm::Expected<std::pair<
    SummaryName, std::map<EntityId, std::unique_ptr<EntitySummaryEncoding>>>>
JSONFormat::encodingSummaryDataMapEntryFromJSON(
    const Object &SummaryDataMapEntryObject, const RawMembers &Raw) const {
  std::optional<llvm::StringRef> OptSummaryNameStr =
      SummaryDataMapEntryObject.getString("summary_name");
  if (!OptSummaryNameStr) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "SummaryName", "summary_name", "string")
        .build();
  }

  SummaryName SN = summaryNameFromJSON(*OptSummaryNameStr);

  std::optional<LazyArray> OptEntityDataArray =
      LazyArray::get(SummaryDataMapEntryObject, Raw, "summary_data");
  if (!OptEntityDataArray) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "EntitySummary entries", "summary_data",
                                "array")
        .build();
  }

  auto ExpectedEncodingDataMap = encodingDataMapFromJSON(*OptEntityDataArray);
  if (!ExpectedEncodingDataMap) {
    return ErrorBuilder::wrap(ExpectedEncodingDataMap.takeError())
        .context(ErrorMessages::ReadingFromField, "EntitySummary entries",
                 "summary_data")
        .build();
  }

  return std::make_pair(std::move(SN), std::move(*ExpectedEncodingDataMap));
}

void JSONFormat::encodingSummaryDataMapEntryToJSON(
    OStream &J, const SummaryName &SN,
    const std::map<EntityId, std::unique_ptr<EntitySummaryEncoding>>
        &EncodingMap) const {
  J.object([&] {
    J.attributeBegin("summary_data");
    encodingDataMapToJSON(J, EncodingMap);
    J.attributeEnd();
    J.attribute("summary_name", summaryNameToJSON(SN));
  });
}

//----------------------------------------------------------------------------
// EncodingSummaryDataMap
//----------------------------------------------------------------------------

llvm::Expected<std::map<
    SummaryName, std::map<EntityId, std::unique_ptr<EntitySummaryEncoding>>>>
JSONFormat::encodingSummaryDataMapFromJSON(
    const LazyArray &SummaryDataArray) const {
  std::map<SummaryName,
           std::map<EntityId, std::unique_ptr<EntitySummaryEncoding>>>
      EncodingSummaryDataMap;

  auto Err = SummaryDataArray.forEachObject(
      "SummaryData entry", {"summary_data"},
      [&](size_t Index, const Object &SummaryDataMapEntryObject,
          const RawMembers &Raw) -> llvm::Error {
        auto ExpectedEntry =
            encodingSummaryDataMapEntryFromJSON(SummaryDataMapEntryObject, Raw);
        if (!ExpectedEntry) {
          return ErrorBuilder::wrap(ExpectedEntry.takeError())
              .context(ErrorMessages::ReadingFromIndex, "SummaryData entry",
                       Index)
              .build();
        }

        auto [SummaryIt, SummaryInserted] =
            EncodingSummaryDataMap.emplace(std::move(*ExpectedEntry));
        if (!SummaryInserted) {
          return ErrorBuilder::create(
                     std::errc::invalid_argument,
                     ErrorMessages::FailedInsertionOnDuplication,
                     "SummaryData entry", Index, SummaryIt->first)
              .build();
        }
        return llvm::Error::success();
      });
  if (Err)
    return std::move(Err);

  return std::move(EncodingSummaryDataMap);
}

void JSONFormat::encodingSummaryDataMapToJSON(
    OStream &J,
    const std::map<SummaryName,
                   std::map<EntityId, std::unique_ptr<EntitySummaryEncoding>>>
        &EncodingSummaryDataMap) const {
  J.array([&] {
    for (const auto &[SN, EncodingMap] : EncodingSummaryDataMap) {
      encodingSummaryDataMapEntryToJSON(J, SN, EncodingMap);
    }
  });
}

} // namespace clang::ssaf
