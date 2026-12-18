//===- JSONFormat.h ---------------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// JSON serialization format implementation.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_SCALABLESTATICANALYSIS_CORE_SERIALIZATION_JSONFORMAT_H
#define LLVM_CLANG_SCALABLESTATICANALYSIS_CORE_SERIALIZATION_JSONFORMAT_H

#include "clang/ScalableStaticAnalysis/Core/Model/EntityLinkage.h"
#include "clang/ScalableStaticAnalysis/Core/Serialization/SerializationFormat.h"
#include "clang/Support/Compiler.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/Registry.h"

#include <set>
#include <vector>

namespace clang::ssaf {

class EntityIdTable;
class EntitySummary;
class SummaryName;

class JSONFormat final : public SerializationFormat {
  using Array = llvm::json::Array;
  using Object = llvm::json::Object;
  using Value = llvm::json::Value;
  using OStream = llvm::json::OStream;

  friend class JSONEntitySummaryEncoding;

public:
  /// Members of a JSON object kept as unparsed JSON text.
  struct RawMembers {
    llvm::StringMap<llvm::StringRef> Members;
    /// The beginning of the document the members are in, which errors count
    /// their offsets from.
    const char *Base = nullptr;
  };

  llvm::Expected<TUSummary> readTUSummary(llvm::StringRef Path) override;

  llvm::Error writeTUSummary(const TUSummary &Summary,
                             llvm::StringRef Path) override;

  llvm::Expected<TUSummaryEncoding>
  readTUSummaryEncoding(llvm::StringRef Path) override;

  llvm::Error writeTUSummaryEncoding(const TUSummaryEncoding &SummaryEncoding,
                                     llvm::StringRef Path) override;

  llvm::Expected<LUSummary> readLUSummary(llvm::StringRef Path) override;

  llvm::Error writeLUSummary(const LUSummary &Summary,
                             llvm::StringRef Path) override;

  llvm::Expected<Artifact> readArtifact(llvm::StringRef Path) override;

  llvm::Error writeArtifact(const Artifact &A, llvm::StringRef Path) override;

  llvm::Expected<ArtifactEncoding>
  readArtifactEncoding(llvm::StringRef Path) override;

  llvm::Error writeArtifactEncoding(const ArtifactEncoding &E,
                                    llvm::StringRef Path) override;

  llvm::Expected<LUSummaryEncoding>
  readLUSummaryEncoding(llvm::StringRef Path) override;

  llvm::Error writeLUSummaryEncoding(const LUSummaryEncoding &SummaryEncoding,
                                     llvm::StringRef Path) override;

  llvm::Expected<StaticLibrary>
  readStaticLibrary(llvm::StringRef Path) override;

  llvm::Error writeStaticLibrary(const StaticLibrary &S,
                                 llvm::StringRef Path) override;

  llvm::Expected<MultiArchStaticLibrary>
  readMultiArchStaticLibrary(llvm::StringRef Path) override;

  llvm::Error writeMultiArchStaticLibrary(const MultiArchStaticLibrary &M,
                                          llvm::StringRef Path) override;

  llvm::Expected<MultiArchSharedLibrary>
  readMultiArchSharedLibrary(llvm::StringRef Path) override;

  llvm::Error writeMultiArchSharedLibrary(const MultiArchSharedLibrary &M,
                                          llvm::StringRef Path) override;

  llvm::Expected<WPASuite> readWPASuite(llvm::StringRef Path) override;

  llvm::Error writeWPASuite(const WPASuite &Suite,
                            llvm::StringRef Path) override;

  void forEachRegisteredAnalysis(
      llvm::function_ref<void(llvm::StringRef Name, llvm::StringRef Desc)>
          Callback) const override;

  void setPrettyPrint(bool Enable) override { PrettyPrint = Enable; }

  using EntityIdToJSONFn = llvm::function_ref<Object(EntityId)>;
  using EntityIdFromJSONFn =
      llvm::function_ref<llvm::Expected<EntityId>(const Object &)>;

  using SerializerFn =
      llvm::function_ref<Object(const EntitySummary &, EntityIdToJSONFn)>;
  using DeserializerFn =
      llvm::function_ref<llvm::Expected<std::unique_ptr<EntitySummary>>(
          const Object &, EntityIdTable &, EntityIdFromJSONFn)>;

  using FormatInfo = FormatInfoEntry<SerializerFn, DeserializerFn>;

  using AnalysisResultSerializerFn =
      llvm::function_ref<Object(const AnalysisResult &, EntityIdToJSONFn)>;
  using AnalysisResultDeserializerFn =
      llvm::function_ref<llvm::Expected<std::unique_ptr<AnalysisResult>>(
          const Object &, EntityIdFromJSONFn)>;

  /// Optional hooks of the codec of an analysis result, for results too large
  /// to hold as one JSON value, which takes many times the memory of its
  /// text. They are given to AnalysisResultRegistry::Add after the serializer
  /// and the deserializer, which are used where a hook is missing: a codec
  /// with both hooks may give neither.
  struct AnalysisResultStreamHooks {
    /// Writes the result as exactly the JSON value the serializer returns,
    /// for instance one element at a time.
    void (*Write)(const AnalysisResult &, OStream &,
                  EntityIdToJSONFn) = nullptr;
    /// Reads a result from a file. The members of the result named in
    /// \c RawKeys are kept as text in the RawMembers (see LazyArray::get);
    /// the others are parsed into the Object.
    llvm::Expected<std::unique_ptr<AnalysisResult>> (*Read)(
        const Object &, const RawMembers &, EntityIdFromJSONFn) = nullptr;
    /// Owned: the hooks outlive the registration that passes them, which may
    /// name the keys with temporaries.
    std::vector<std::string> RawKeys;
  };

  using AnalysisResultRegistry =
      SerializationFormat::AnalysisResultRegistryGenerator<
          JSONFormat, AnalysisResultSerializerFn, AnalysisResultDeserializerFn,
          AnalysisResultStreamHooks>;

  /// A JSON array: either parsed, or the text of a member kept as text
  /// (see RawMembers), whose elements are parsed one at a time.
  class LazyArray {
  public:
    explicit LazyArray(const Array &Parsed) : Parsed(&Parsed) {}

    /// The array at \p Key of an object split into the parsed members
    /// \p Small and the members kept as text \p Raw, or std::nullopt if it
    /// is missing or not an array.
    static std::optional<LazyArray>
    get(const Object &Small, const RawMembers &Raw, llvm::StringRef Key);

    /// Calls \p F with each element in order.
    llvm::Error forEach(
        llvm::function_ref<llvm::Error(size_t Index, const Value &Element)> F)
        const;

    /// Calls \p F with each element in order, each an object, which \p Desc
    /// names in errors. The members named in \p RawKeys of an element read
    /// from text are kept as text.
    llvm::Error forEachObject(
        llvm::StringRef Desc, llvm::ArrayRef<llvm::StringRef> RawKeys,
        llvm::function_ref<llvm::Error(size_t Index, const Object &Element,
                                       const RawMembers &Raw)>
            F) const;

  private:
    LazyArray(llvm::StringRef Text, const char *Base)
        : Text(Text), Base(Base) {}

    const Array *Parsed = nullptr;
    llvm::StringRef Text;
    const char *Base = nullptr;
  };

private:
  static std::map<SummaryName, FormatInfo> initFormatInfos();
  const std::map<SummaryName, FormatInfo> FormatInfos = initFormatInfos();

  /// Whether writes indent the output; they write compact JSON otherwise.
  bool PrettyPrint = false;

  /// Parses a TUSummary from an already-validated root JSON object. The
  /// caller is responsible for verifying the self-describing type field
  /// and for wrapping any returned error with file-path context. Its members
  /// kept as text (see \c readJSONObject) are in \p Raw.
  llvm::Expected<TUSummary> readTUSummaryFromObject(const Object &Root,
                                                    const RawMembers &Raw);

  /// Parses an LUSummary from an already-validated root JSON object. See
  /// \c readTUSummaryFromObject for caller responsibilities. Its members
  /// kept as text (see \c readJSONObject) are in \p Raw.
  llvm::Expected<LUSummary> readLUSummaryFromObject(const Object &Root,
                                                    const RawMembers &Raw);

  /// Parses a TUSummaryEncoding from an already-validated root JSON
  /// object. See \c readTUSummaryFromObject for caller responsibilities and
  /// \p Raw.
  llvm::Expected<TUSummaryEncoding>
  readTUSummaryEncodingFromObject(const Object &Root, const RawMembers &Raw);

  /// Parses an LUSummaryEncoding from an already-validated root JSON
  /// object. See \c readTUSummaryFromObject for caller responsibilities and
  /// \p Raw.
  llvm::Expected<LUSummaryEncoding>
  readLUSummaryEncodingFromObject(const Object &Root, const RawMembers &Raw);

  /// Parses a StaticLibrary from an already-validated root JSON object.
  /// See \c readTUSummaryFromObject for caller responsibilities and \p Raw.
  llvm::Expected<StaticLibrary>
  readStaticLibraryFromObject(const Object &Root, const RawMembers &Raw);

  /// Parses a MultiArchStaticLibrary from an already-validated root JSON
  /// object. See \c readTUSummaryFromObject for caller responsibilities and
  /// \p Raw.
  llvm::Expected<MultiArchStaticLibrary>
  readMultiArchStaticLibraryFromObject(const Object &Root,
                                       const RawMembers &Raw);

  /// Parses a MultiArchSharedLibrary from an already-validated root JSON
  /// object. See \c readTUSummaryFromObject for caller responsibilities and
  /// \p Raw.
  llvm::Expected<MultiArchSharedLibrary>
  readMultiArchSharedLibraryFromObject(const Object &Root,
                                       const RawMembers &Raw);

  // The writers below stream a document to an OStream piece by piece instead
  // of building it as one JSON value first. Each writes exactly one complete
  // JSON value, even when it returns an error, and writes object keys in
  // sorted order, as printing a JSON value does. That order is maintained by
  // hand in each writer; OutputLayoutTest checks it for every artifact.

  /// Writes a TUSummaryEncoding as a JSON object including its
  /// self-describing \c type field. Used both by \c writeTUSummaryEncoding
  /// and by the StaticLibrary writer to emit member entries.
  void tuSummaryEncodingToJSON(OStream &J, const TUSummaryEncoding &SE) const;

  /// Writes a StaticLibrary as a JSON object including its
  /// self-describing \c type field. Used both by \c writeStaticLibrary
  /// and by the MultiArchStaticLibrary writer to emit per-arch slices.
  void staticLibraryToJSON(OStream &J, const StaticLibrary &S) const;

  /// Writes an LUSummaryEncoding as a JSON object including its
  /// self-describing \c type field. Used both by \c writeLUSummaryEncoding
  /// and by the MultiArchSharedLibrary writer to emit per-arch slices.
  void luSummaryEncodingToJSON(OStream &J, const LUSummaryEncoding &E) const;

  /// Parses a WPASuite from an already-validated root JSON object. See
  /// \c readTUSummaryFromObject for caller responsibilities. Its members
  /// kept as text (see \c readJSONObject) are in \p Raw.
  llvm::Expected<WPASuite> readWPASuiteFromObject(const Object &Root,
                                                  const RawMembers &Raw);

  uint64_t entityIdToJSON(EntityId EI) const;

  static llvm::Expected<EntityId>
  entityIdFromJSONObject(const Object &EntityIdObject);
  /// The entity id at \p Field of \p Obj, a number.
  static llvm::Expected<EntityId> entityIdFieldFromJSON(const Object &Obj,
                                                        llvm::StringRef Field);
  static Object entityIdToJSONObject(EntityId EI);

  llvm::Expected<BuildNamespace>
  buildNamespaceFromJSON(const Object &BuildNamespaceObject) const;
  Object buildNamespaceToJSON(const BuildNamespace &BN) const;

  llvm::Expected<NestedBuildNamespace>
  nestedBuildNamespaceFromJSON(const Array &NestedBuildNamespaceArray) const;
  Array nestedBuildNamespaceToJSON(const NestedBuildNamespace &NBN) const;

  llvm::Expected<EntityName>
  tuEntityNameFromJSON(const Object &EntityNameObject) const;
  Object tuEntityNameToJSON(const EntityName &EN) const;

  llvm::Expected<EntityName>
  luEntityNameFromJSON(const Object &EntityNameObject) const;
  Object luEntityNameToJSON(const EntityName &EN) const;

  llvm::Expected<EntityLinkage>
  entityLinkageFromJSON(const Object &EntityLinkageObject) const;
  Object entityLinkageToJSON(const EntityLinkage &EL) const;

  llvm::Expected<std::pair<EntityName, EntityId>>
  tuEntityIdTableEntryFromJSON(const Object &EntityIdTableEntryObject) const;
  llvm::Expected<EntityIdTable>
  tuEntityIdTableFromJSON(const LazyArray &EntityIdTableArray) const;
  Object tuEntityIdTableEntryToJSON(const EntityName &EN, EntityId EI) const;
  void tuEntityIdTableToJSON(OStream &J, const EntityIdTable &IdTable) const;

  llvm::Expected<std::pair<EntityName, EntityId>>
  luEntityIdTableEntryFromJSON(const Object &EntityIdTableEntryObject) const;
  llvm::Expected<EntityIdTable>
  luEntityIdTableFromJSON(const LazyArray &EntityIdTableArray) const;
  Object luEntityIdTableEntryToJSON(const EntityName &EN, EntityId EI) const;
  void luEntityIdTableToJSON(OStream &J, const EntityIdTable &IdTable) const;

  llvm::Expected<std::pair<EntityId, EntityLinkage>>
  linkageTableEntryFromJSON(const Object &LinkageTableEntryObject) const;
  Object linkageTableEntryToJSON(EntityId EI, const EntityLinkage &EL) const;

  llvm::Expected<std::map<EntityId, EntityLinkage>>
  linkageTableFromJSON(const LazyArray &LinkageTableArray,
                       std::set<EntityId> ExpectedIds) const;
  /// Reads the id table and the linkage table of a TU summary, or of an LU
  /// summary if \p LinkUnit, from \p Root and \p Raw.
  llvm::Error
  readTablesFromJSON(const Object &Root, const RawMembers &Raw, bool LinkUnit,
                     EntityIdTable &IdTable,
                     std::map<EntityId, EntityLinkage> &LinkageTable) const;
  void linkageTableToJSON(
      OStream &J, const std::map<EntityId, EntityLinkage> &LinkageTable) const;

  llvm::Expected<std::unique_ptr<EntitySummary>>
  entitySummaryFromJSON(const SummaryName &SN,
                        const Object &EntitySummaryObject,
                        EntityIdTable &IdTable) const;
  llvm::Expected<Object> entitySummaryToJSON(const SummaryName &SN,
                                             const EntitySummary &ES) const;

  llvm::Expected<std::pair<EntityId, std::unique_ptr<EntitySummary>>>
  entityDataMapEntryFromJSON(const Object &EntityDataMapEntryObject,
                             const SummaryName &SN,
                             EntityIdTable &IdTable) const;
  llvm::Expected<Object>
  entityDataMapEntryToJSON(const EntityId EI,
                           const std::unique_ptr<EntitySummary> &EntitySummary,
                           const SummaryName &SN) const;
  llvm::Expected<std::map<EntityId, std::unique_ptr<EntitySummary>>>
  entityDataMapFromJSON(const SummaryName &SN, const LazyArray &EntityDataArray,
                        EntityIdTable &IdTable) const;
  llvm::Error
  entityDataMapToJSON(OStream &J, const SummaryName &SN,
                      const std::map<EntityId, std::unique_ptr<EntitySummary>>
                          &EntityDataMap) const;

  llvm::Expected<std::pair<SummaryName,
                           std::map<EntityId, std::unique_ptr<EntitySummary>>>>
  summaryDataMapEntryFromJSON(const Object &SummaryDataObject,
                              const RawMembers &Raw,
                              EntityIdTable &IdTable) const;
  llvm::Error summaryDataMapEntryToJSON(
      OStream &J, const SummaryName &SN,
      const std::map<EntityId, std::unique_ptr<EntitySummary>> &SD) const;

  llvm::Expected<
      std::map<SummaryName, std::map<EntityId, std::unique_ptr<EntitySummary>>>>
  summaryDataMapFromJSON(const LazyArray &SummaryDataArray,
                         EntityIdTable &IdTable) const;
  llvm::Error summaryDataMapToJSON(
      OStream &J,
      const std::map<SummaryName,
                     std::map<EntityId, std::unique_ptr<EntitySummary>>>
          &SummaryDataMap) const;

  llvm::Expected<std::pair<EntityId, std::unique_ptr<EntitySummaryEncoding>>>
  encodingDataMapEntryFromJSON(const Object &EntityDataMapEntryObject,
                               const RawMembers &Raw) const;
  void encodingDataMapEntryToJSON(
      OStream &J, EntityId EI,
      const std::unique_ptr<EntitySummaryEncoding> &Encoding) const;

  llvm::Expected<std::map<EntityId, std::unique_ptr<EntitySummaryEncoding>>>
  encodingDataMapFromJSON(const LazyArray &EntityDataArray) const;
  void encodingDataMapToJSON(
      OStream &J,
      const std::map<EntityId, std::unique_ptr<EntitySummaryEncoding>>
          &EncodingDataMap) const;

  llvm::Expected<std::pair<
      SummaryName, std::map<EntityId, std::unique_ptr<EntitySummaryEncoding>>>>
  encodingSummaryDataMapEntryFromJSON(const Object &SummaryDataMapEntryObject,
                                      const RawMembers &Raw) const;
  void encodingSummaryDataMapEntryToJSON(
      OStream &J, const SummaryName &SN,
      const std::map<EntityId, std::unique_ptr<EntitySummaryEncoding>>
          &EncodingMap) const;

  llvm::Expected<std::map<
      SummaryName, std::map<EntityId, std::unique_ptr<EntitySummaryEncoding>>>>
  encodingSummaryDataMapFromJSON(const LazyArray &SummaryDataArray) const;
  void encodingSummaryDataMapToJSON(
      OStream &J,
      const std::map<SummaryName,
                     std::map<EntityId, std::unique_ptr<EntitySummaryEncoding>>>
          &EncodingSummaryDataMap) const;

  llvm::Expected<std::pair<AnalysisName, std::unique_ptr<AnalysisResult>>>
  analysisResultMapEntryFromJSON(const Object &Entry,
                                 const RawMembers &Raw) const;

  llvm::Expected<std::map<AnalysisName, std::unique_ptr<AnalysisResult>>>
  analysisResultMapFromJSON(const LazyArray &ResultsArray) const;
  /// Writes \p Data with \p ToJSON writing each entity id.
  llvm::Error analysisResultMapToJSON(
      OStream &J,
      const std::map<AnalysisName, std::unique_ptr<AnalysisResult>> &Data,
      EntityIdToJSONFn ToJSON) const;
};

} // namespace clang::ssaf

LLVM_DECLARE_REGISTRY_EX(CLANG_ABI_EXPORT,
                         llvm::Registry<clang::ssaf::JSONFormat::FormatInfo>)
LLVM_DECLARE_REGISTRY_EX(
    CLANG_ABI_EXPORT,
    llvm::Registry<clang::ssaf::JSONFormat::AnalysisResultRegistry::Codec>)

#endif // LLVM_CLANG_SCALABLESTATICANALYSIS_CORE_SERIALIZATION_JSONFORMAT_H
