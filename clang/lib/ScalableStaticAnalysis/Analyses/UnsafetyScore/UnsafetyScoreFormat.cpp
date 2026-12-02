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
//                     "ordinal": 1, "by": "known-non-null"}]}
//
// "ordinal" is omitted when it is zero, and "by" when nothing decided the
// verdict, i.e. the obligation is unsafe.
//
// What conditional mechanisms would decide, if they are in force, is listed
// (when "by" is omitted and there is any) as
//
//   "if": {"webkit-checked": "trapped", "webkit-ref-counted": "suppressed"}
//
// mapping each mechanism to the verdict it decides, or to "suppressed" when
// the developer suppressed the warning it would give about the operation.
//
//===----------------------------------------------------------------------===//

#include "SSAFAnalysesCommon.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "clang/ScalableStaticAnalysis/Core/Serialization/JSONFormat.h"
#include "llvm/ADT/STLExtras.h"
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
    if (O.By != Mechanism::None)
      Obj["by"] = toString(O.By);
    Object If;
    for (const ConditionalVerdict &C : O.Conditional)
      If[toString(C.By)] = toString(C.getVerdict());
    if (!If.empty())
      Obj["if"] = std::move(If);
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
    if (const llvm::json::Value *By = Obj->get("by")) {
      std::optional<llvm::StringRef> Name = By->getAsString();
      std::optional<Mechanism> M =
          Name ? mechanismFromString(*Name) : std::nullopt;
      if (!M || isConditional(*M))
        return makeSawButExpectedError(*By, "a mechanism");
      O.By = *M;
    }
    if (const llvm::json::Value *If = Obj->get("if")) {
      const Object *Verdicts = If->getAsObject();
      if (!Verdicts)
        return makeSawButExpectedError(*If, "an object at key 'if'");
      if (O.By != Mechanism::None)
        return makeSawButExpectedError(*If, "no key 'if' with a key 'by'");
      // Sorted, so that the summary is the same whatever the key order.
      std::vector<std::pair<llvm::StringRef, const llvm::json::Value *>>
          Entries;
      for (const auto &[Key, Value] : *Verdicts)
        Entries.push_back({Key, &Value});
      llvm::sort(Entries, llvm::less_first());
      for (auto [Name, Value] : Entries) {
        std::optional<Mechanism> M = mechanismFromString(Name);
        if (!M || !isConditional(*M))
          return makeSawButExpectedError(
              *If, "a conditional mechanism, not '%s'", Name.str().c_str());
        std::optional<llvm::StringRef> Decided = Value->getAsString();
        bool Suppressed = Decided && *Decided == toString(Verdict::Suppressed);
        if (!Suppressed && Decided != toString(getVerdict(*M)))
          return makeSawButExpectedError(
              *Value, "'%s' or '%s'", toString(getVerdict(*M)).str().c_str(),
              toString(Verdict::Suppressed).str().c_str());
        O.addConditional(*M, Suppressed);
      }
    }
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
