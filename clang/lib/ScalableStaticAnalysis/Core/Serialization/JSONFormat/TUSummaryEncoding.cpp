//===- TUSummaryEncoding.cpp ----------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "JSONFormatImpl.h"

#include "clang/ScalableStaticAnalysis/Core/EntityLinker/TUSummaryEncoding.h"
#include "llvm/TargetParser/Triple.h"

#include <set>

namespace clang::ssaf {

//----------------------------------------------------------------------------
// TUSummaryEncoding
//----------------------------------------------------------------------------

llvm::Expected<TUSummaryEncoding>
JSONFormat::readTUSummaryEncoding(llvm::StringRef Path) {
  // The tables and the summaries are read one entry at a time from the text,
  // and each summary is kept as its text.
  Object RootObject;
  RawMembers Raw;
  auto ExpectedBuffer =
      readJSONObject(Path, "TUSummary", {"data", "id_table", "linkage_table"},
                     RootObject, Raw);
  if (!ExpectedBuffer) {
    return ErrorBuilder::wrap(ExpectedBuffer.takeError())
        .context(ErrorMessages::ReadingFromFile, "TUSummary", Path)
        .build();
  }

  if (auto Err = checkSummaryType(RootObject, JSONTypeValueTUSummary)) {
    return ErrorBuilder::wrap(std::move(Err))
        .context(ErrorMessages::ReadingFromFile, "TUSummary", Path)
        .build();
  }

  auto ExpectedEncoding = readTUSummaryEncodingFromObject(RootObject, Raw);
  if (!ExpectedEncoding) {
    return ErrorBuilder::wrap(ExpectedEncoding.takeError())
        .context(ErrorMessages::ReadingFromFile, "TUSummary", Path)
        .build();
  }

  return std::move(*ExpectedEncoding);
}

llvm::Expected<TUSummaryEncoding>
JSONFormat::readTUSummaryEncodingFromObject(const Object &RootObject,
                                            const RawMembers &Raw) {
  auto OptTargetTriple = RootObject.getString("target_triple");
  if (!OptTargetTriple) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "TargetTriple", "target_triple", "string")
        .build();
  }

  if (auto Err = validateNormalizedTargetTriple(*OptTargetTriple)) {
    return ErrorBuilder::wrap(std::move(Err))
        .context(ErrorMessages::ReadingFromField, "TargetTriple",
                 "target_triple")
        .build();
  }

  llvm::Triple T(*OptTargetTriple);

  const Object *TUNamespaceObject = RootObject.getObject("tu_namespace");
  if (!TUNamespaceObject) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "BuildNamespace", "tu_namespace", "object")
        .build();
  }

  auto ExpectedTUNamespace = buildNamespaceFromJSON(*TUNamespaceObject);
  if (!ExpectedTUNamespace) {
    return ErrorBuilder::wrap(ExpectedTUNamespace.takeError())
        .context(ErrorMessages::ReadingFromField, "BuildNamespace",
                 "tu_namespace")
        .build();
  }

  TUSummaryEncoding Encoding(std::move(T), std::move(*ExpectedTUNamespace));

  if (auto Err =
          readTablesFromJSON(RootObject, Raw, /*LinkUnit=*/false,
                             getIdTable(Encoding), getLinkageTable(Encoding)))
    return std::move(Err);

  {
    std::optional<LazyArray> SummaryDataArray =
        LazyArray::get(RootObject, Raw, "data");
    if (!SummaryDataArray) {
      return ErrorBuilder::create(std::errc::invalid_argument,
                                  ErrorMessages::FailedToReadObjectAtField,
                                  "SummaryData entries", "data", "array")
          .build();
    }

    auto ExpectedEncodingSummaryDataMap =
        encodingSummaryDataMapFromJSON(*SummaryDataArray);
    if (!ExpectedEncodingSummaryDataMap) {
      return ErrorBuilder::wrap(ExpectedEncodingSummaryDataMap.takeError())
          .context(ErrorMessages::ReadingFromField, "SummaryData entries",
                   "data")
          .build();
    }

    getData(Encoding) = std::move(*ExpectedEncodingSummaryDataMap);
  }

  return std::move(Encoding);
}

llvm::Error
JSONFormat::writeTUSummaryEncoding(const TUSummaryEncoding &SummaryEncoding,
                                   llvm::StringRef Path) {
  auto Emit = [&](OStream &J) {
    tuSummaryEncodingToJSON(J, SummaryEncoding);
    return llvm::Error::success();
  };

  if (auto Error = writeJSON(Path, PrettyPrint, Emit)) {
    return ErrorBuilder::wrap(std::move(Error))
        .context(ErrorMessages::WritingToFile, "TUSummary", Path)
        .build();
  }

  return llvm::Error::success();
}

void JSONFormat::tuSummaryEncodingToJSON(
    OStream &J, const TUSummaryEncoding &SummaryEncoding) const {
  J.object([&] {
    J.attributeBegin("data");
    encodingSummaryDataMapToJSON(J, getData(SummaryEncoding));
    J.attributeEnd();

    J.attributeBegin("id_table");
    tuEntityIdTableToJSON(J, getIdTable(SummaryEncoding));
    J.attributeEnd();

    J.attributeBegin("linkage_table");
    linkageTableToJSON(J, getLinkageTable(SummaryEncoding));
    J.attributeEnd();

    J.attribute("target_triple", llvm::Triple::normalize(
                                     getTargetTriple(SummaryEncoding).str()));

    J.attribute("tu_namespace",
                buildNamespaceToJSON(getTUNamespace(SummaryEncoding)));

    J.attribute(JSONTypeKey, JSONTypeValueTUSummary);
  });
}

} // namespace clang::ssaf
