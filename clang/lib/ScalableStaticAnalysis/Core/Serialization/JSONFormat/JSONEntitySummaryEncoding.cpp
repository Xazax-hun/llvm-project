//===- JSONEntitySummaryEncoding.cpp --------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "JSONEntitySummaryEncoding.h"
#include "JSONFormatImpl.h"
#include "clang/ScalableStaticAnalysis/Core/EntityLinker/EntitySummaryMerger.h"
#include "clang/ScalableStaticAnalysis/Core/Model/EntityIdTable.h"
#include <optional>

namespace clang::ssaf {

llvm::Error JSONEntitySummaryEncoding::patchEntityIdObject(
    llvm::json::Object &Obj, const std::map<EntityId, EntityId> &Table,
    llvm::json::Value *AtVal) {

  if (Obj.size() != 1) {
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

  auto OldId = JSONFormat::makeEntityId(*OptEntityIdIndex);
  auto It = Table.find(OldId);
  if (It == Table.end()) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToPatchEntityIdNotInTable,
                                OldId)
        .build();
  }

  *AtVal = static_cast<uint64_t>(JSONFormat::getIndex(It->second));

  return llvm::Error::success();
}

llvm::Error JSONEntitySummaryEncoding::patchRegularObject(
    llvm::json::Object &Obj, const std::map<EntityId, EntityId> &Table) {
  for (auto &[Key, Val] : Obj) {
    if (auto Err = patchValue(Val, Table)) {
      return Err;
    }
  }
  return llvm::Error::success();
}

llvm::Error JSONEntitySummaryEncoding::patchObject(
    llvm::json::Object &Obj, const std::map<EntityId, EntityId> &Table) {

  llvm::json::Value *AtVal = Obj.get(JSONEntityIdKey);
  return AtVal ? patchEntityIdObject(Obj, Table, AtVal)
               : patchRegularObject(Obj, Table);
}

llvm::Error JSONEntitySummaryEncoding::patchValue(
    llvm::json::Value &V, const std::map<EntityId, EntityId> &Table) {
  if (llvm::json::Object *Obj = V.getAsObject()) {
    if (auto Err = patchObject(*Obj, Table)) {
      return Err;
    }
  } else if (llvm::json::Array *Arr = V.getAsArray()) {
    for (auto &Val : *Arr) {
      if (auto Err = patchValue(Val, Table)) {
        return Err;
      }
    }
  }
  return llvm::Error::success();
}

bool JSONEntitySummaryEncoding::patchCompactText(
    llvm::StringRef Text, const std::map<EntityId, EntityId> &Table,
    std::string &Out) {
  const std::string Key = std::string("\"") + JSONEntityIdKey + "\":";
  Out.clear();
  Out.reserve(Text.size());
  size_t Copied = 0;
  bool InString = false;
  for (size_t I = 0; I < Text.size(); ++I) {
    char C = Text[I];
    if (InString) {
      if (C == '\\')
        ++I;
      else if (C == '"')
        InString = false;
      continue;
    }
    if (C == '"') {
      InString = true;
      continue;
    }
    if ((C != '{' && C != ',') || !Text.substr(I + 1).starts_with(Key))
      continue;
    // Keys are sorted: an entity id object is one with its only key first.
    if (C == ',')
      return false;
    size_t Begin = I + 1 + Key.size();
    size_t End = Begin;
    while (End < Text.size() && llvm::isDigit(Text[End]))
      ++End;
    uint64_t Index;
    if (End == Text.size() || Text[End] != '}' ||
        Text.slice(Begin, End).getAsInteger(10, Index))
      return false;
    auto It = Table.find(JSONFormat::makeEntityId(Index));
    if (It == Table.end())
      return false;
    Out.append(Text.data() + Copied, Begin - Copied);
    Out += std::to_string(JSONFormat::getIndex(It->second));
    Copied = End;
    I = End;
  }
  Out.append(Text.data() + Copied, Text.size() - Copied);
  return true;
}

JSONEntitySummaryEncoding::JSONEntitySummaryEncoding(
    const llvm::json::Object &Summary) {
  llvm::raw_string_ostream OS(Text);
  llvm::json::OStream J(OS);
  // Sorted keys, as writing the object as a JSON value does; this does not
  // copy the object into one.
  J.object([&] {
    for (const Object::value_type *KV : llvm::json::sortedElements(Summary))
      J.attribute(KV->first, KV->second);
  });
}

llvm::Expected<llvm::json::Value> JSONEntitySummaryEncoding::parse() const {
  return llvm::json::parse(Text);
}

llvm::Error JSONEntitySummaryEncoding::patch(
    const std::map<EntityId, EntityId> &EntityResolutionTable) {
  std::string Patched;
  if (patchCompactText(Text, EntityResolutionTable, Patched)) {
    Text = std::move(Patched);
    return llvm::Error::success();
  }
  auto Data = parse();
  if (!Data)
    return Data.takeError();
  if (auto Err = patchValue(*Data, EntityResolutionTable))
    return Err;
  Text.clear();
  llvm::raw_string_ostream(Text) << *Data;
  return llvm::Error::success();
}

llvm::Error JSONEntitySummaryEncoding::mergeValue(
    const SummaryName &Name, const EntitySummaryMerger &Merger,
    const llvm::json::Value &FromData, EntityIdTable &IdTable) {
  auto IntoData = parse();
  if (!IntoData)
    return IntoData.takeError();
  const llvm::json::Object *IntoObj = IntoData->getAsObject();
  const llvm::json::Object *FromObj = FromData.getAsObject();
  if (!IntoObj || !FromObj)
    return ErrorBuilder::create(std::errc::invalid_argument,
                                "cannot merge '{0}' summaries that are not "
                                "JSON objects",
                                Name)
        .build();

  // Not cached: a JSONFormat only sees the formats registered when it is
  // constructed.
  const JSONFormat Format;
  auto Into = Format.entitySummaryFromJSON(Name, *IntoObj, IdTable);
  if (!Into)
    return Into.takeError();
  auto From = Format.entitySummaryFromJSON(Name, *FromObj, IdTable);
  if (!From)
    return From.takeError();
  Merger.merge(**Into, **From);
  auto Merged = Format.entitySummaryToJSON(Name, **Into);
  if (!Merged)
    return Merged.takeError();
  Text = JSONEntitySummaryEncoding(*Merged).Text;
  return llvm::Error::success();
}

llvm::Error JSONEntitySummaryEncoding::merge(const SummaryName &Name,
                                             EntitySummaryEncoding &Other,
                                             EntityIdTable &IdTable) {
  std::unique_ptr<EntitySummaryMerger> Merger =
      makeEntitySummaryMerger(Name.str());
  if (!Merger)
    return llvm::Error::success();

  // Every encoding a JSONFormat reads is a JSONEntitySummaryEncoding.
  auto FromData = static_cast<JSONEntitySummaryEncoding &>(Other).parse();
  if (!FromData)
    return FromData.takeError();
  return mergeValue(Name, *Merger, *FromData, IdTable);
}

llvm::Error JSONEntitySummaryEncoding::patchAndMerge(
    const SummaryName &Name, EntitySummaryEncoding &Other,
    const std::map<EntityId, EntityId> &EntityResolutionTable,
    EntityIdTable &IdTable) {
  // Other is patched as text, not parsed and printed: most duplicates are
  // only compared. If the text does not patch, its value tells the error.
  auto &OtherText = static_cast<JSONEntitySummaryEncoding &>(Other).Text;
  std::string FromText;
  std::optional<llvm::json::Value> FromData;
  if (!patchCompactText(OtherText, EntityResolutionTable, FromText)) {
    auto Parsed = static_cast<JSONEntitySummaryEncoding &>(Other).parse();
    if (!Parsed)
      return Parsed.takeError();
    if (auto Err = patchValue(*Parsed, EntityResolutionTable))
      return Err;
    FromText.clear();
    llvm::raw_string_ostream(FromText) << *Parsed;
    FromData = std::move(*Parsed);
  }
  auto GetFromData = [&]() -> llvm::Error {
    if (FromData)
      return llvm::Error::success();
    auto Parsed = llvm::json::parse(FromText);
    if (!Parsed)
      return Parsed.takeError();
    FromData = std::move(*Parsed);
    return llvm::Error::success();
  };

  std::unique_ptr<EntitySummaryMerger> Merger =
      makeEntitySummaryMerger(Name.str());
  if (!Merger)
    return llvm::Error::success();
  if (!Merger->isIdempotent()) {
    if (auto Err = GetFromData())
      return Err;
    return mergeValue(Name, *Merger, *FromData, IdTable);
  }

  // Most duplicates are copies of the same summary, from a header many
  // translation units include. Once this summary is merged, a copy of what
  // it started from or of what it is now changes nothing. (Before the first
  // merge it may: a merge also rewrites a summary into a normal form.)
  if (Merged && (FromText == Text || FromText == Original))
    return llvm::Error::success();
  if (auto Err = GetFromData())
    return Err;
  std::string Before = Text;
  if (auto Err = mergeValue(Name, *Merger, *FromData, IdTable))
    return Err;
  // Until the text first changes, it is what the summary started from.
  if (Original.empty() && Text != Before)
    Original = std::move(Before);
  Merged = true;
  return llvm::Error::success();
}

} // namespace clang::ssaf
