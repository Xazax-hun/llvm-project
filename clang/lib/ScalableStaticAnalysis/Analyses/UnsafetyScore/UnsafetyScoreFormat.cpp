//===- UnsafetyScoreFormat.cpp --------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// JSON serialization of UnsafetyScoreEntitySummary:
//
//   {"files": ["/path/a.cpp"],
//    "obligations": [{"category": "null", "file": 0, "line": 3, "column": 5,
//                     "ordinal": 1, "verdict": "discharged",
//                     "by": "known-non-null"}]}
//
// "ordinal" is omitted when it is zero, "verdict" when it is "unsafe", and
// "by" when it is "none".
//
//===----------------------------------------------------------------------===//

#include "SSAFAnalysesCommon.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "clang/ScalableStaticAnalysis/Core/Serialization/JSONFormat.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/JSON.h"
#include <limits>

using namespace clang;
using namespace ssaf;
using Array = llvm::json::Array;
using Object = llvm::json::Object;

static Object serialize(const EntitySummary &S, JSONFormat::EntityIdToJSONFn) {
  const auto &Summary = static_cast<const UnsafetyScoreEntitySummary &>(S);
  Array Files;
  for (const std::string &F : Summary.Files)
    Files.push_back(F);
  Array Obligations;
  for (const Obligation &O : Summary.Obligations) {
    Object Obj{{"category", toString(O.Category)},
               {"file", O.File},
               {"line", O.Line},
               {"column", O.Column}};
    if (O.Ordinal)
      Obj["ordinal"] = O.Ordinal;
    if (O.Result != Verdict::Unsafe)
      Obj["verdict"] = toString(O.Result);
    if (O.By != Mechanism::None)
      Obj["by"] = toString(O.By);
    Obligations.push_back(std::move(Obj));
  }
  return Object{{"files", std::move(Files)},
                {"obligations", std::move(Obligations)}};
}

static llvm::Expected<unsigned> readUnsigned(const Object &Obj,
                                             llvm::StringRef Key) {
  const llvm::json::Value *V = Obj.get(Key);
  if (!V)
    return makeSawButExpectedError(Obj, "an object with a key '%s'",
                                   Key.str().c_str());
  std::optional<int64_t> Int = V->getAsInteger();
  if (!Int || *Int < 0 || *Int > std::numeric_limits<unsigned>::max())
    return makeSawButExpectedError(*V, "an unsigned integer at key '%s'",
                                   Key.str().c_str());
  return static_cast<unsigned>(*Int);
}

/// Reads the optional enumerator at \p Key of \p Obj into \p Out.
template <typename EnumT>
static llvm::Error
readOptionalEnum(const Object &Obj, llvm::StringRef Key, EnumT &Out,
                 std::optional<EnumT> (*FromString)(llvm::StringRef),
                 llvm::StringRef Description) {
  const llvm::json::Value *V = Obj.get(Key);
  if (!V)
    return llvm::Error::success();
  std::optional<llvm::StringRef> Name = V->getAsString();
  std::optional<EnumT> Value = Name ? FromString(*Name) : std::nullopt;
  if (!Value)
    return makeSawButExpectedError(*V, "%s", Description.str().c_str());
  Out = *Value;
  return llvm::Error::success();
}

static llvm::Expected<std::unique_ptr<EntitySummary>>
deserialize(const Object &Data, EntityIdTable &,
            JSONFormat::EntityIdFromJSONFn) {
  auto Summary = std::make_unique<UnsafetyScoreEntitySummary>();

  const Array *Files = Data.getArray("files");
  if (!Files)
    return makeSawButExpectedError(Data, "an array at key 'files'");
  for (const llvm::json::Value &F : *Files) {
    std::optional<llvm::StringRef> Path = F.getAsString();
    if (!Path)
      return makeSawButExpectedError(F, "a string");
    Summary->Files.push_back(Path->str());
  }

  const Array *Obligations = Data.getArray("obligations");
  if (!Obligations)
    return makeSawButExpectedError(Data, "an array at key 'obligations'");
  for (const llvm::json::Value &V : *Obligations) {
    const Object *Obj = V.getAsObject();
    if (!Obj)
      return makeSawButExpectedError(V, "an object");

    const llvm::json::Value *CategoryValue = Obj->get("category");
    if (!CategoryValue)
      return makeSawButExpectedError(*Obj, "an object with a key 'category'");
    std::optional<llvm::StringRef> CategoryName = CategoryValue->getAsString();
    std::optional<ObligationCategory> Category =
        CategoryName ? categoryFromString(*CategoryName) : std::nullopt;
    if (!Category)
      return makeSawButExpectedError(*CategoryValue, "an obligation category");

    Obligation O{*Category, 0, 0, 0};
    for (auto [Field, Key] :
         {std::pair{&O.File, "file"}, std::pair{&O.Line, "line"},
          std::pair{&O.Column, "column"}}) {
      llvm::Expected<unsigned> Value = readUnsigned(*Obj, Key);
      if (!Value)
        return Value.takeError();
      *Field = *Value;
    }
    if (Obj->get("ordinal")) {
      llvm::Expected<unsigned> Ordinal = readUnsigned(*Obj, "ordinal");
      if (!Ordinal)
        return Ordinal.takeError();
      O.Ordinal = *Ordinal;
    }
    if (llvm::Error Err = readOptionalEnum(*Obj, "verdict", O.Result,
                                           verdictFromString, "a verdict"))
      return std::move(Err);
    if (llvm::Error Err = readOptionalEnum(*Obj, "by", O.By,
                                           mechanismFromString, "a mechanism"))
      return std::move(Err);
    if ((O.Result == Verdict::Discharged) != (O.By != Mechanism::None))
      return makeSawButExpectedError(
          *Obj, "an obligation with a \"by\" key exactly when its "
                "\"verdict\" is \"discharged\"");
    if (O.File >= Summary->Files.size())
      return makeSawButExpectedError(*Obj->get("file"),
                                     "a file index less than %zu",
                                     Summary->Files.size());
    Summary->Obligations.push_back(O);
  }
  return std::move(Summary);
}

namespace {
struct UnsafetyScoreJSONFormatInfo final : JSONFormat::FormatInfo {
  UnsafetyScoreJSONFormatInfo()
      : JSONFormat::FormatInfo(UnsafetyScoreEntitySummary::summaryName(),
                               serialize, deserialize) {}
};
} // namespace

static llvm::Registry<JSONFormat::FormatInfo>::Add<UnsafetyScoreJSONFormatInfo>
    RegisterFormatInfo(UnsafetyScoreEntitySummary::Name,
                       "JSON Format info for UnsafetyScoreEntitySummary");

namespace clang::ssaf {
// NOLINTNEXTLINE(misc-use-internal-linkage)
volatile int UnsafetyScoreJSONFormatAnchorSource = 0;
} // namespace clang::ssaf
