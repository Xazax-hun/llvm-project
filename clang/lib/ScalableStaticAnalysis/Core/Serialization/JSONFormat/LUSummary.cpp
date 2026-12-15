//===- LUSummary.cpp ------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "JSONFormatImpl.h"

#include "clang/ScalableStaticAnalysis/Core/EntityLinker/LUSummary.h"
#include "llvm/TargetParser/Triple.h"

#include <set>

namespace clang::ssaf {

//----------------------------------------------------------------------------
// LUSummary
//----------------------------------------------------------------------------

llvm::Expected<LUSummary> JSONFormat::readLUSummary(llvm::StringRef Path) {
  // The tables and the summaries are read one entry at a time from the text.
  Object RootObject;
  RawMembers Raw;
  auto ExpectedBuffer =
      readJSONObject(Path, "LUSummary", {"data", "id_table", "linkage_table"},
                     RootObject, Raw);
  if (!ExpectedBuffer) {
    return ErrorBuilder::wrap(ExpectedBuffer.takeError())
        .context(ErrorMessages::ReadingFromFile, "LUSummary", Path)
        .build();
  }

  if (auto Err = checkSummaryType(RootObject, JSONTypeValueLUSummary)) {
    return ErrorBuilder::wrap(std::move(Err))
        .context(ErrorMessages::ReadingFromFile, "LUSummary", Path)
        .build();
  }

  auto ExpectedSummary = readLUSummaryFromObject(RootObject, Raw);
  if (!ExpectedSummary) {
    return ErrorBuilder::wrap(ExpectedSummary.takeError())
        .context(ErrorMessages::ReadingFromFile, "LUSummary", Path)
        .build();
  }

  return std::move(*ExpectedSummary);
}

llvm::Expected<LUSummary>
JSONFormat::readLUSummaryFromObject(const Object &RootObject,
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

  const Array *LUNamespaceArray = RootObject.getArray("lu_namespace");
  if (!LUNamespaceArray) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "NestedBuildNamespace", "lu_namespace", "array")
        .build();
  }

  auto ExpectedLUNamespace = nestedBuildNamespaceFromJSON(*LUNamespaceArray);
  if (!ExpectedLUNamespace) {
    return ErrorBuilder::wrap(ExpectedLUNamespace.takeError())
        .context(ErrorMessages::ReadingFromField, "NestedBuildNamespace",
                 "lu_namespace")
        .build();
  }

  LUSummary Summary(std::move(T), std::move(*ExpectedLUNamespace));

  if (auto Err =
          readTablesFromJSON(RootObject, Raw, /*LinkUnit=*/true,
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

llvm::Error JSONFormat::writeLUSummary(const LUSummary &S,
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
    luEntityIdTableToJSON(J, getIdTable(S));
    J.attributeEnd();

    J.attributeBegin("linkage_table");
    linkageTableToJSON(J, getLinkageTable(S));
    J.attributeEnd();

    J.attribute("lu_namespace", nestedBuildNamespaceToJSON(getLUNamespace(S)));

    J.attribute("target_triple",
                llvm::Triple::normalize(getTargetTriple(S).str()));

    J.attribute(JSONTypeKey, JSONTypeValueLUSummary);

    J.objectEnd();
    return llvm::Error::success();
  };

  if (auto Error = writeJSON(Path, PrettyPrint, Emit)) {
    return ErrorBuilder::wrap(std::move(Error))
        .context(ErrorMessages::WritingToFile, "LUSummary", Path)
        .build();
  }

  return llvm::Error::success();
}

} // namespace clang::ssaf
