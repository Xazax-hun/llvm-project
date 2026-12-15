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

llvm::Error JSONEntitySummaryEncoding::patchCompactText(
    llvm::StringRef Text, const std::map<EntityId, EntityId> &Table,
    std::string &Out) {
  auto NotAnEntityId = [] {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadEntityIdObject,
                                JSONEntityIdKey)
        .build();
  };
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
    // Keys are sorted: an entity id object is one with its only key first,
    // and its value a uint64_t.
    if (C == ',')
      return NotAnEntityId();
    size_t Begin = I + 1 + Key.size();
    size_t End = Begin;
    while (End < Text.size() && llvm::isDigit(Text[End]))
      ++End;
    uint64_t Index;
    if (End == Text.size() || Text[End] != '}' ||
        Text.slice(Begin, End).getAsInteger(10, Index))
      return NotAnEntityId();
    EntityId Old = JSONFormat::makeEntityId(Index);
    auto It = Table.find(Old);
    if (It == Table.end()) {
      return ErrorBuilder::create(
                 std::errc::invalid_argument,
                 ErrorMessages::FailedToPatchEntityIdNotInTable, Old)
          .build();
    }
    Out.append(Text.data() + Copied, Begin - Copied);
    Out += std::to_string(JSONFormat::getIndex(It->second));
    Copied = End;
    I = End;
  }
  Out.append(Text.data() + Copied, Text.size() - Copied);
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
  std::string Patched;
  if (auto Err = patchCompactText(Text, EntityResolutionTable, Patched))
    return Err;
  Text = std::move(Patched);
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
  const std::string &FromText =
      static_cast<JSONEntitySummaryEncoding &>(Other).Text;
  // Most duplicates are copies of the same summary, from a header many
  // translation units include. Once this summary is merged, a copy of what
  // it started from or of what it is now changes nothing. (Before the first
  // merge it may: a merge also rewrites a summary into a normal form.)
  if (Merger->isIdempotent() && Merged &&
      (FromText == Text || FromText == Original))
    return llvm::Error::success();

  auto IntoData = parse();
  if (!IntoData)
    return IntoData.takeError();
  auto FromData = llvm::json::parse(FromText);
  if (!FromData)
    return FromData.takeError();
  const llvm::json::Object *IntoObj = IntoData->getAsObject();
  const llvm::json::Object *FromObj = FromData->getAsObject();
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
  Merger->merge(**Into, **From);
  auto MergedObj = Format.entitySummaryToJSON(Name, **Into);
  if (!MergedObj)
    return MergedObj.takeError();
  std::string MergedText = JSONEntitySummaryEncoding(*MergedObj).Text;
  // Until the text first changes, it is what the summary started from; only
  // an idempotent merger looks at either.
  if (Merger->isIdempotent()) {
    if (Original.empty() && MergedText != Text)
      Original = std::move(Text);
    Merged = true;
  }
  Text = std::move(MergedText);
  return llvm::Error::success();
}

} // namespace clang::ssaf
