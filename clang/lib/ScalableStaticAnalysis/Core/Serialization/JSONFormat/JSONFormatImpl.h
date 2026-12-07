//===- JSONFormatImpl.h -----------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Internal implementation header shared by all translation units in the
// JSONFormat subdirectory. Not part of the public API.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_LIB_ScalableStaticAnalysis_CORE_SERIALIZATION_JSONFORMAT_JSONFORMATIMPL_H
#define LLVM_CLANG_LIB_ScalableStaticAnalysis_CORE_SERIALIZATION_JSONFORMAT_JSONFORMATIMPL_H

#include "../../ModelStringConversions.h"
#include "JSONEntitySummaryEncoding.h"
#include "clang/ScalableStaticAnalysis/Core/EntityLinker/EntitySummaryEncoding.h"
#include "clang/ScalableStaticAnalysis/Core/Model/EntityLinkage.h"
#include "clang/ScalableStaticAnalysis/Core/Serialization/JSONFormat.h"
#include "clang/ScalableStaticAnalysis/Core/Support/ErrorBuilder.h"
#include "clang/ScalableStaticAnalysis/Core/Support/FormatProviders.h"
#include "clang/ScalableStaticAnalysis/Core/WholeProgramAnalysis/AnalysisName.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Registry.h"

namespace clang::ssaf {

using Array = llvm::json::Array;
using Object = llvm::json::Object;
using Value = llvm::json::Value;

//----------------------------------------------------------------------------
// File Format Constant
//----------------------------------------------------------------------------

inline constexpr const char *JSONFormatFileExtension = ".json";

//----------------------------------------------------------------------------
// Error Message Constants
//----------------------------------------------------------------------------

namespace ErrorMessages {

inline constexpr const char *FailedToReadFile =
    "failed to read file '{0}': {1}";
inline constexpr const char *FailedToWriteFile =
    "failed to write file '{0}': {1}";
inline constexpr const char *FileNotFound = "file does not exist";
inline constexpr const char *FileIsDirectory =
    "path is a directory, not a file";
inline constexpr const char *FileIsNotJSON =
    "file does not end with '{0}' extension";
inline constexpr const char *FileExists = "file already exists";
inline constexpr const char *ParentDirectoryNotFound =
    "parent directory does not exist";

inline constexpr const char *ReadingFromField = "reading {0} from field '{1}'";
inline constexpr const char *WritingToField = "writing {0} to field '{1}'";
inline constexpr const char *ReadingFromIndex = "reading {0} from index '{1}'";
inline constexpr const char *WritingToIndex = "writing {0} to index '{1}'";
inline constexpr const char *ReadingFromFile = "reading {0} from file '{1}'";
inline constexpr const char *WritingToFile = "writing {0} to file '{1}'";

inline constexpr const char *FailedInsertionOnDuplication =
    "failed to insert {0} at index '{1}': encountered duplicate '{2}'";

inline constexpr const char *FailedToReadObject =
    "failed to read {0}: expected JSON {1}";
inline constexpr const char *FailedToReadObjectAtField =
    "failed to read {0} from field '{1}': expected JSON {2}";
inline constexpr const char *FailedToReadObjectAtIndex =
    "failed to read {0} from index '{1}': expected JSON {2}";

inline constexpr const char *MismatchedSummaryType =
    "expected '{0}' for field '{1}' but got '{2}'";
inline constexpr const char *MismatchedNestedNamespace =
    "field '{0}' does not equal the enclosing artifact's namespace";
inline constexpr const char *UnknownArtifactType =
    "unknown value '{0}' for field '{1}': expected '{2}', '{3}', or '{4}'";
inline constexpr const char *UnknownArtifactEncodingType =
    "unknown value '{0}' for field '{1}': expected '{2}', '{3}', '{4}', '{5}', "
    "or '{6}'";

inline constexpr const char *FailedToDeserializeEntitySummaryNoFormatInfo =
    "failed to deserialize EntitySummary: no FormatInfo registered for '{0}'";
inline constexpr const char *FailedToSerializeEntitySummaryNoFormatInfo =
    "failed to serialize EntitySummary: no FormatInfo registered for '{0}'";

inline constexpr const char *FailedToDeserializeEntitySummaryMissingData =
    "failed to deserialize EntitySummary: null EntitySummary data for '{0}'";
inline constexpr const char *FailedToSerializeEntitySummaryMissingData =
    "JSONFormat - null EntitySummary data for '{0}'";

inline constexpr const char
    *FailedToDeserializeEntitySummaryMismatchedSummaryName =
        "failed to deserialize EntitySummary: EntitySummary data for '{0}' "
        "reports mismatched '{1}'";
inline constexpr const char
    *FailedToSerializeEntitySummaryMismatchedSummaryName =
        "JSONFormat - EntitySummary data for '{0}' reports mismatched '{1}'";

inline constexpr const char *InvalidBuildNamespaceKind =
    "invalid BuildNamespaceKind value '{0}' for field 'kind'";

inline constexpr const char *InvalidEntityLinkageType =
    "invalid EntityLinkageType value '{0}' for field 'type'";

inline constexpr const char *FailedToDeserializeLinkageTableExtraId =
    "failed to deserialize LinkageTable: extra '{0}' not present in IdTable";

inline constexpr const char *FailedToDeserializeLinkageTableMissingId =
    "failed to deserialize LinkageTable: missing '{0}' present in IdTable";

inline constexpr const char *FailedToReadEntityIdObject =
    "failed to read EntityId: expected JSON object with a single '{0}' key "
    "mapped to a number (unsigned 64-bit integer)";

inline constexpr const char *FailedToPatchEntityIdNotInTable =
    "failed to patch EntityId: '{0}' not found in entity resolution table";

inline constexpr const char *TargetTripleNotNormalized =
    "target triple '{0}' is not in normalized form (expected '{1}')";

} // namespace ErrorMessages

//----------------------------------------------------------------------------
// Entity Id JSON Representation
//----------------------------------------------------------------------------

/// An entity ID is encoded as the single-key object {"@": <index>}.
inline constexpr const char *JSONEntityIdKey = "@";

//----------------------------------------------------------------------------
// Summary Type JSON Representation
//----------------------------------------------------------------------------

/// Root-object key naming the summary kind so files are self-describing.
inline constexpr const char *JSONTypeKey = "type";

/// Value written to \c JSONTypeKey for serialized \c TUSummary files.
inline constexpr const char *JSONTypeValueTUSummary = "TUSummary";

/// Value written to \c JSONTypeKey for serialized \c LUSummary files.
inline constexpr const char *JSONTypeValueLUSummary = "LUSummary";

/// Value written to \c JSONTypeKey for serialized \c StaticLibrary files.
inline constexpr const char *JSONTypeValueStaticLibrary = "StaticLibrary";

/// Value written to \c JSONTypeKey for serialized \c MultiArchStaticLibrary
/// files.
inline constexpr const char *JSONTypeValueMultiArchStaticLibrary =
    "MultiArchStaticLibrary";

/// Value written to \c JSONTypeKey for serialized \c MultiArchSharedLibrary
/// files.
inline constexpr const char *JSONTypeValueMultiArchSharedLibrary =
    "MultiArchSharedLibrary";

/// Value written to \c JSONTypeKey for serialized \c WPASuite files.
inline constexpr const char *JSONTypeValueWPASuite = "WPASuite";

/// Reads the \c JSONTypeKey field from the root object and verifies it
/// equals \p ExpectedType. Returns success or an error with the field
/// missing/mismatch detail.
llvm::Error checkSummaryType(const Object &RootObject,
                             llvm::StringRef ExpectedType);

/// Reads the \c JSONTypeKey field from the root object as a string.
/// Returns the string on success; on error, the message is suitable for
/// callers that want to report the missing field themselves.
llvm::Expected<llvm::StringRef> readSummaryType(const Object &RootObject);

//----------------------------------------------------------------------------
// JSON Reader and Writer
//----------------------------------------------------------------------------

llvm::Expected<Value> readJSON(llvm::StringRef Path);

using RawMembers = JSONFormat::RawMembers;

/// Splits \p Text, a JSON object, into its members. The members named in
/// \p RawKeys are kept as text in \p Raw; the others are parsed into \p Small.
/// Large documents are read this way so that they are never held as one JSON
/// value: a JSON value takes many times the memory of its text. \p Text is
/// part of the document that begins at \p Base (\p Text itself if null),
/// which errors count their offsets from. Of duplicate keys, the last wins,
/// as with llvm::json::parse.
llvm::Error scanJSONObject(llvm::StringRef Text,
                           llvm::ArrayRef<llvm::StringRef> RawKeys,
                           Object &Small, RawMembers &Raw,
                           const char *Base = nullptr);

/// Calls \p F with the index and the text of each element of \p Text, a JSON
/// array, in order. \p Base is as for \c scanJSONObject.
llvm::Error forEachJSONArrayElementText(
    llvm::StringRef Text, const char *Base,
    llvm::function_ref<llvm::Error(size_t, llvm::StringRef)> F);

/// Reads the JSON object in \p Path as \c readJSON does, but splits it with
/// \c scanJSONObject. \p Raw points into the returned buffer. Errors when the
/// file does not hold a JSON object, which \p Desc names; for a small file,
/// the same errors as \c readJSON.
llvm::Expected<std::unique_ptr<llvm::MemoryBuffer>>
readJSONObject(llvm::StringRef Path, llvm::StringRef Desc,
               llvm::ArrayRef<llvm::StringRef> RawKeys, Object &Root,
               RawMembers &Raw);

/// A JSON array of objects: either parsed, or JSON text whose elements are
/// parsed one at a time.
class JSONObjectArray {
public:
  explicit JSONObjectArray(const Array &Parsed) : Parsed(&Parsed) {}

  /// \p Text must be a JSON array, in the document that begins at \p Base;
  /// its elements are checked as they are read.
  static JSONObjectArray fromText(llvm::StringRef Text, const char *Base) {
    assert(Text.starts_with("[") && "not a JSON array");
    JSONObjectArray A;
    A.Text = Text;
    A.Base = Base;
    return A;
  }

  using Callback = llvm::function_ref<llvm::Error(
      size_t Index, const Object &Element, const RawMembers &Raw)>;

  /// Calls \p F with each element in order. The members named in \p RawKeys
  /// of an element read from text are kept as text (see \c scanJSONObject).
  /// \p Desc names an element in errors.
  llvm::Error forEach(llvm::StringRef Desc,
                      llvm::ArrayRef<llvm::StringRef> RawKeys,
                      Callback F) const;

private:
  JSONObjectArray() = default;

  const Array *Parsed = nullptr;
  llvm::StringRef Text;
  const char *Base = nullptr;
};

/// The array member \p Key of an object split by \c scanJSONObject, or
/// std::nullopt if it is missing or not an array.
std::optional<JSONObjectArray>
getObjectArray(const Object &Small, const RawMembers &Raw, llvm::StringRef Key);

/// Creates \p Path and writes to it the JSON value that \p Emit streams,
/// followed by a newline. The output is indented by two spaces per level if
/// \p Pretty, and compact otherwise. \p Emit must write exactly one complete
/// value, even when it returns an error. If \p Emit or writing fails, the file
/// is removed and the error returned.
llvm::Error
writeJSON(llvm::StringRef Path, bool Pretty,
          llvm::function_ref<llvm::Error(llvm::json::OStream &)> Emit);

//----------------------------------------------------------------------------
// SummaryName helpers (free functions, anonymous-namespace in .cpp)
//----------------------------------------------------------------------------

SummaryName summaryNameFromJSON(llvm::StringRef SummaryNameStr);
llvm::StringRef summaryNameToJSON(const SummaryName &SN);

//----------------------------------------------------------------------------
// AnalysisName helpers
//----------------------------------------------------------------------------

AnalysisName analysisNameFromJSON(llvm::StringRef AnalysisNameStr);
llvm::StringRef analysisNameToJSON(const AnalysisName &AN);

//----------------------------------------------------------------------------
// BuildNamespaceKind helpers
//----------------------------------------------------------------------------

llvm::Expected<BuildNamespaceKind>
buildNamespaceKindFromJSON(llvm::StringRef BuildNamespaceKindStr);

// Provided for consistency with respect to rest of the codebase.
llvm::StringRef buildNamespaceKindToJSON(BuildNamespaceKind BNK);

//----------------------------------------------------------------------------
// EntityLinkageType helpers
//----------------------------------------------------------------------------

llvm::Expected<EntityLinkageType>
entityLinkageTypeFromJSON(llvm::StringRef EntityLinkageTypeStr);

// Provided for consistency with respect to rest of the codebase.
llvm::StringRef entityLinkageTypeToJSON(EntityLinkageType LT);

//----------------------------------------------------------------------------
// TargetTriple helpers
//----------------------------------------------------------------------------

/// Validates that \p Triple is a target triple string in normalized form.
/// Returns success if \p Triple equals \c llvm::Triple::normalize(Triple),
/// otherwise returns an \c invalid_argument error describing the expected
/// normalized form.
llvm::Error validateNormalizedTargetTriple(llvm::StringRef Triple);

} // namespace clang::ssaf

#endif // LLVM_CLANG_LIB_ScalableStaticAnalysis_CORE_SERIALIZATION_JSONFORMAT_JSONFORMATIMPL_H
