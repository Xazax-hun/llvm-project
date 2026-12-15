//===- TUSummary.cpp ------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "JSONFormatImpl.h"

#include "clang/ScalableStaticAnalysis/Core/TUSummary/TUSummary.h"
#include "llvm/TargetParser/Triple.h"

#include <set>

namespace clang::ssaf {

//----------------------------------------------------------------------------
// TUSummary
//----------------------------------------------------------------------------

llvm::Expected<TUSummary> JSONFormat::readTUSummary(llvm::StringRef Path) {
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

  auto ExpectedSummary = readTUSummaryFromObject(RootObject, Raw);
  if (!ExpectedSummary) {
    return ErrorBuilder::wrap(ExpectedSummary.takeError())
        .context(ErrorMessages::ReadingFromFile, "TUSummary", Path)
        .build();
  }

  return std::move(*ExpectedSummary);
}

llvm::Expected<TUSummary>
JSONFormat::readTUSummaryFromObject(const Object &RootObject,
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

  TUSummary Summary(std::move(T), std::move(*ExpectedTUNamespace));

  if (auto Err =
          readTablesFromJSON(RootObject, Raw, /*LinkUnit=*/false,
                             getIdTable(Summary), getLinkageTable(Summary)))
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

    auto ExpectedSummaryDataMap =
        summaryDataMapFromJSON(*SummaryDataArray, getIdTable(Summary));
    if (!ExpectedSummaryDataMap) {
      return ErrorBuilder::wrap(ExpectedSummaryDataMap.takeError())
          .context(ErrorMessages::ReadingFromField, "SummaryData entries",
                   "data")
          .build();
    }

    getData(Summary) = std::move(*ExpectedSummaryDataMap);
  }

  return std::move(Summary);
}

llvm::Error JSONFormat::writeTUSummary(const TUSummary &S,
                                       llvm::StringRef Path) {
  auto Emit = [&](OStream &J) -> llvm::Error {
    J.objectBegin();

    J.attributeBegin("data");
    llvm::Error Err = summaryDataMapToJSON(J, getData(S));
    J.attributeEnd();
    if (Err) {
      J.objectEnd();
      return Err;
    }

    J.attributeBegin("id_table");
    tuEntityIdTableToJSON(J, getIdTable(S));
    J.attributeEnd();

    J.attributeBegin("linkage_table");
    linkageTableToJSON(J, getLinkageTable(S));
    J.attributeEnd();

    J.attribute("target_triple",
                llvm::Triple::normalize(getTargetTriple(S).str()));

    J.attribute("tu_namespace", buildNamespaceToJSON(getTUNamespace(S)));

    J.attribute(JSONTypeKey, JSONTypeValueTUSummary);

    J.objectEnd();
    return llvm::Error::success();
  };

  if (auto Error = writeJSON(Path, PrettyPrint, Emit)) {
    return ErrorBuilder::wrap(std::move(Error))
        .context(ErrorMessages::WritingToFile, "TUSummary", Path)
        .build();
  }

  return llvm::Error::success();
}

} // namespace clang::ssaf
