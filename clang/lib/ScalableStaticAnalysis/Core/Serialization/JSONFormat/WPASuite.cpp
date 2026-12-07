//===- WPASuite.cpp -------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "JSONFormatImpl.h"

#include "clang/ScalableStaticAnalysis/Core/WholeProgramAnalysis/WPASuite.h"

namespace clang::ssaf {

//----------------------------------------------------------------------------
// AnalysisResultMapEntry
//----------------------------------------------------------------------------

llvm::Expected<std::pair<AnalysisName, std::unique_ptr<AnalysisResult>>>
JSONFormat::analysisResultMapEntryFromJSON(const Object &Entry,
                                           const RawMembers &Raw) const {
  auto OptName = Entry.getString("analysis_name");
  if (!OptName) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "AnalysisName", "analysis_name", "string")
        .build();
  }

  AnalysisName Name = analysisNameFromJSON(*OptName);

  auto ExpectedCodec = AnalysisResultRegistry::instantiate(Name);
  if (!ExpectedCodec) {
    return ExpectedCodec.takeError();
  }

  auto NotObject = [] {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "AnalysisResult", "result", "object")
        .build();
  };

  // A result kept as text is read by the read hook of its codec, or parsed
  // whole for the deserializer.
  std::optional<Value> Parsed;
  const Object *ResultObj = Entry.getObject("result");
  auto RawIt = Raw.Members.find("result");
  if (RawIt != Raw.Members.end()) {
    llvm::StringRef Text = RawIt->second;
    if (!Text.starts_with("{"))
      return NotObject();
    const AnalysisResultStreamHooks &Hooks = (*ExpectedCodec)->hooks();
    if (Hooks.Read) {
      Object Small;
      RawMembers ResultRaw;
      if (auto Err =
              scanJSONObject(Text, Hooks.RawKeys, Small, ResultRaw, Raw.Base))
        return std::move(Err);
      auto ExpectedResult =
          Hooks.Read(Small, ResultRaw, &entityIdFromJSONObject);
      if (!ExpectedResult)
        return ExpectedResult.takeError();
      return std::make_pair(std::move(Name), std::move(*ExpectedResult));
    }
    auto ExpectedValue = parseJSONSlice(Text, Raw.Base);
    if (!ExpectedValue)
      return ExpectedValue.takeError();
    Parsed = std::move(*ExpectedValue);
    ResultObj = Parsed->getAsObject();
  }
  if (!ResultObj)
    return NotObject();

  auto ExpectedResult =
      (*ExpectedCodec)->deserialize(*ResultObj, &entityIdFromJSONObject);
  if (!ExpectedResult) {
    return ExpectedResult.takeError();
  }

  return std::make_pair(std::move(Name), std::move(*ExpectedResult));
}

llvm::Expected<Object> JSONFormat::analysisResultMapEntryToJSON(
    const AnalysisName &Name, const std::unique_ptr<AnalysisResult> &Result,
    EntityIdToJSONFn ToJSON) const {
  auto ExpectedCodec = AnalysisResultRegistry::instantiate(Name);
  if (!ExpectedCodec) {
    return ExpectedCodec.takeError();
  }

  Object Entry;
  Entry["analysis_name"] = analysisNameToJSON(Name);
  Entry["result"] = (*ExpectedCodec)->serialize(*Result, ToJSON);
  return Entry;
}

//----------------------------------------------------------------------------
// AnalysisResultMap
//----------------------------------------------------------------------------

llvm::Expected<std::map<AnalysisName, std::unique_ptr<AnalysisResult>>>
JSONFormat::analysisResultMapFromJSON(const LazyArray &ResultsArray) const {
  std::map<AnalysisName, std::unique_ptr<AnalysisResult>> Results;

  auto Err = ResultsArray.forEachObject(
      "WPA result entry", {"result"},
      [&](size_t I, const Object &Entry, const RawMembers &Raw) -> llvm::Error {
        auto ExpectedPair = analysisResultMapEntryFromJSON(Entry, Raw);
        if (!ExpectedPair) {
          return ErrorBuilder::wrap(ExpectedPair.takeError())
              .context(ErrorMessages::ReadingFromIndex, "WPA result entry", I)
              .build();
        }

        auto [Name, Result] = std::move(*ExpectedPair);
        bool Inserted = Results.try_emplace(Name, std::move(Result)).second;
        if (!Inserted) {
          return ErrorBuilder::create(
                     std::errc::invalid_argument,
                     ErrorMessages::FailedInsertionOnDuplication, "WPA result",
                     I, Name)
              .build();
        }
        return llvm::Error::success();
      });
  if (Err)
    return std::move(Err);
  return std::move(Results);
}

llvm::Error JSONFormat::analysisResultMapToJSON(
    OStream &J,
    const std::map<AnalysisName, std::unique_ptr<AnalysisResult>> &Data,
    EntityIdToJSONFn ToJSON) const {
  J.arrayBegin();
  for (const auto &Entry : Data) {
    const AnalysisName &Name = Entry.first;
    const std::unique_ptr<AnalysisResult> &Result = Entry.second;
    auto ExpectedCodec = AnalysisResultRegistry::instantiate(Name);
    if (!ExpectedCodec) {
      J.arrayEnd();
      return ExpectedCodec.takeError();
    }
    if (auto *Write = (*ExpectedCodec)->hooks().Write) {
      J.object([&] {
        J.attribute("analysis_name", analysisNameToJSON(Name));
        J.attributeBegin("result");
        Write(*Result, J, ToJSON);
        J.attributeEnd();
      });
      continue;
    }
    auto ExpectedEntry = analysisResultMapEntryToJSON(Name, Result, ToJSON);
    if (!ExpectedEntry) {
      J.arrayEnd();
      return ExpectedEntry.takeError();
    }
    J.value(std::move(*ExpectedEntry));
  }
  J.arrayEnd();
  return llvm::Error::success();
}

//----------------------------------------------------------------------------
// WPASuite
//----------------------------------------------------------------------------

llvm::Expected<WPASuite> JSONFormat::readWPASuite(llvm::StringRef Path) {
  // The id table and the results are read one entry at a time from the text.
  Object RootObject;
  RawMembers Raw;
  auto ExpectedBuffer = readJSONObject(
      Path, "WPASuite", {"id_table", "results"}, RootObject, Raw);
  if (!ExpectedBuffer) {
    return ErrorBuilder::wrap(ExpectedBuffer.takeError())
        .context(ErrorMessages::ReadingFromFile, "WPASuite", Path)
        .build();
  }

  if (auto Err = checkSummaryType(RootObject, JSONTypeValueWPASuite)) {
    return ErrorBuilder::wrap(std::move(Err))
        .context(ErrorMessages::ReadingFromFile, "WPASuite", Path)
        .build();
  }

  auto ExpectedSuite = readWPASuiteFromObject(RootObject, Raw);
  if (!ExpectedSuite) {
    return ErrorBuilder::wrap(ExpectedSuite.takeError())
        .context(ErrorMessages::ReadingFromFile, "WPASuite", Path)
        .build();
  }

  return std::move(*ExpectedSuite);
}

llvm::Expected<WPASuite>
JSONFormat::readWPASuiteFromObject(const Object &RootObject,
                                   const RawMembers &Raw) {
  WPASuite Suite = makeWPASuite();

  {
    std::optional<LazyArray> IdTableArray =
        LazyArray::get(RootObject, Raw, "id_table");
    if (!IdTableArray) {
      return ErrorBuilder::create(std::errc::invalid_argument,
                                  ErrorMessages::FailedToReadObjectAtField,
                                  "IdTable", "id_table", "array")
          .build();
    }

    auto ExpectedIdTable = luEntityIdTableFromJSON(*IdTableArray);
    if (!ExpectedIdTable) {
      return ErrorBuilder::wrap(ExpectedIdTable.takeError())
          .context(ErrorMessages::ReadingFromField, "IdTable", "id_table")
          .build();
    }

    getIdTable(Suite) = std::move(*ExpectedIdTable);
  }

  {
    std::optional<LazyArray> ResultsArray =
        LazyArray::get(RootObject, Raw, "results");
    if (!ResultsArray) {
      return ErrorBuilder::create(std::errc::invalid_argument,
                                  ErrorMessages::FailedToReadObjectAtField,
                                  "WPA results", "results", "array")
          .build();
    }

    auto ExpectedResultsMap = analysisResultMapFromJSON(*ResultsArray);
    if (!ExpectedResultsMap) {
      return ErrorBuilder::wrap(ExpectedResultsMap.takeError())
          .context(ErrorMessages::ReadingFromField, "WPA results", "results")
          .build();
    }

    getData(Suite) = std::move(*ExpectedResultsMap);
  }

  return std::move(Suite);
}

llvm::Error JSONFormat::writeWPASuite(const WPASuite &Suite,
                                      llvm::StringRef Path) {
  // Only the entities the results refer to are written: the id table of the
  // whole link unit would be most of the file. They are found by writing the
  // results to nowhere first, which serializes the results twice.
  std::set<EntityId> Referenced;
  {
    llvm::raw_null_ostream Nowhere;
    OStream J(Nowhere);
    auto Record = [&](EntityId EI) {
      Referenced.insert(EI);
      return entityIdToJSONObject(EI);
    };
    // An error is returned by the write below.
    llvm::consumeError(analysisResultMapToJSON(J, getData(Suite), Record));
  }

  auto Emit = [&](OStream &J) -> llvm::Error {
    J.objectBegin();

    J.attributeArray("id_table", [&] {
      for (const auto &[EntityName, EntityId] :
           getEntities(getIdTable(Suite))) {
        if (Referenced.count(EntityId))
          J.value(luEntityIdTableEntryToJSON(EntityName, EntityId));
      }
    });

    J.attributeBegin("results");
    llvm::Error Err =
        analysisResultMapToJSON(J, getData(Suite), &entityIdToJSONObject);
    J.attributeEnd();
    if (Err) {
      J.objectEnd();
      return Err;
    }

    J.attribute(JSONTypeKey, JSONTypeValueWPASuite);

    J.objectEnd();
    return llvm::Error::success();
  };

  if (auto Error = writeJSON(Path, PrettyPrint, Emit)) {
    return ErrorBuilder::wrap(std::move(Error))
        .context(ErrorMessages::WritingToFile, "WPASuite", Path)
        .build();
  }

  return llvm::Error::success();
}

} // namespace clang::ssaf
