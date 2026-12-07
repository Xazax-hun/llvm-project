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
  // Other is patched as a JSON value and merged from it: not printed and
  // parsed again.
  auto FromData = static_cast<JSONEntitySummaryEncoding &>(Other).parse();
  if (!FromData)
    return FromData.takeError();
  if (auto Err = patchValue(*FromData, EntityResolutionTable))
    return Err;

  std::unique_ptr<EntitySummaryMerger> Merger =
      makeEntitySummaryMerger(Name.str());
  if (!Merger)
    return llvm::Error::success();
  if (!Merger->isIdempotent())
    return mergeValue(Name, *Merger, *FromData, IdTable);

  // Most duplicates are copies of the same summary, from a header many
  // translation units include. Once this summary is merged, a copy of what
  // it started from or of what it is now changes nothing. (Before the first
  // merge it may: a merge also rewrites a summary into a normal form.)
  std::string FromText;
  llvm::raw_string_ostream(FromText) << *FromData;
  if (Merged && (FromText == Text || FromText == Original))
    return llvm::Error::success();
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
