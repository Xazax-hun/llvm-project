//===- UnsafetyScoreFormat.cpp --------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// JSON serialization of UnsafetyScoreEntitySummary and of the whole-program
// UnsafetyScoreResult. The format is described in UnsafetyScore.md ("Reading
// summaries"). The writers write the short forms; the readers also take the
// long ones, and check what the analysis relies on (the types, the names of
// enumerators, the indices into the tables of a result and the files of a
// summary, the entity ids), not what only keeps the files canonical.
//
//===----------------------------------------------------------------------===//

#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScoreAnalysis.h"
#include "clang/ScalableStaticAnalysis/Core/EntityLinker/EntitySummaryMerger.h"
#include "clang/ScalableStaticAnalysis/Core/Serialization/JSONFormat.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/JSON.h"
#include <limits>
#include <map>
#include <tuple>

using namespace clang;
using namespace ssaf;
using llvm::json::Array;
using llvm::json::Object;
using llvm::json::ObjectMapper;
using llvm::json::Path;
using llvm::json::Value;

/// The short keys, which UnsafetyScore.md lists.
namespace keys {
constexpr llvm::StringLiteral Files = "fs";
constexpr llvm::StringLiteral Obligations = "o";
constexpr llvm::StringLiteral Calls = "x";
constexpr llvm::StringLiteral Definition = "d";
constexpr llvm::StringLiteral File = "fi";
constexpr llvm::StringLiteral Line = "l";
constexpr llvm::StringLiteral Column = "c";
constexpr llvm::StringLiteral Expansion = "e";
constexpr llvm::StringLiteral Ordinal = "n";
constexpr llvm::StringLiteral Category = "k";
constexpr llvm::StringLiteral Param = "p";
constexpr llvm::StringLiteral Export = "ex";
constexpr llvm::StringLiteral Callee = "f";
constexpr llvm::StringLiteral Args = "a";
constexpr llvm::StringLiteral This = "t";
constexpr llvm::StringLiteral Forwards = "fw";
constexpr llvm::StringLiteral Opaque = "op";
constexpr llvm::StringLiteral ForwardsLocal = "lc";
constexpr llvm::StringLiteral ForwardsView = "vw";
constexpr llvm::StringLiteral ForwardsAlso = "fa";
constexpr llvm::StringLiteral Unknown = "u";
constexpr llvm::StringLiteral Lifetime = "lt";
constexpr llvm::StringLiteral Escape = "es";
constexpr llvm::StringLiteral Into = "in";
constexpr llvm::StringLiteral OpaqueBy = "oq";
constexpr llvm::StringLiteral NoEscape = "ne";
constexpr llvm::StringLiteral LifetimeOwner = "lo";
constexpr llvm::StringLiteral ExportCounts = "ec";
constexpr llvm::StringLiteral LifetimeVouched = "lv";
} // namespace keys

/// The code of an argument that only has its into, "own-storage".
constexpr llvm::StringLiteral OwnStorageCode = "own";

//===----------------------------------------------------------------------===//
// Writing
//===----------------------------------------------------------------------===//

static void serializeConditional(Object &Obj,
                                 const std::vector<ConditionalVerdict> &C) {
  Object If;
  for (const ConditionalVerdict &V : C)
    If[toString(V.By)] = toString(V.getVerdict());
  if (!If.empty())
    Obj["if"] = std::move(If);
}

static void serializeExpansion(Object &Obj, uint64_t Expansion) {
  if (Expansion)
    Obj[keys::Expansion] = llvm::utohexstr(Expansion, /*LowerCase=*/true,
                                           /*Width=*/16);
}

/// Writes the index \p File of a file of a summary, unless it is the first.
static void serializeFile(Object &Obj, unsigned File) {
  if (File)
    Obj[keys::File] = File;
}

static void serializeLocation(Object &Obj, const DeclarationLocation &L) {
  serializeFile(Obj, L.File);
  Obj[keys::Line] = L.Line;
  Obj[keys::Column] = L.Column;
  serializeExpansion(Obj, L.Expansion);
}

/// Writes the parameter \p P of a summary: "this" for ImplicitObjectParam,
/// otherwise its index.
static Value serializeParam(unsigned P) {
  if (P == ImplicitObjectParam)
    return "this";
  return P;
}

static Object serializeAnnotation(const CheckedAnnotation &A) {
  Object Obj{{"kind", toString(A.Kind)}, {keys::Param, A.Param}};
  if (!A.Trusted)
    Obj["trusted"] = false;
  if (!A.Reason.empty())
    Obj["reason"] = A.Reason;
  if (!A.ParamName.empty())
    Obj["param_name"] = A.ParamName;
  return Obj;
}

/// Writes the locations of copies in other files \p Elsewhere (see
/// mergeSummaries) at key "elsewhere" of \p Obj, unless there are none.
static void
serializeElsewhere(Object &Obj,
                   const std::vector<DeclarationLocation> &Elsewhere) {
  Array Locations;
  for (const DeclarationLocation &L : Elsewhere) {
    Object At;
    serializeLocation(At, L);
    Locations.push_back(std::move(At));
  }
  if (!Locations.empty())
    Obj["elsewhere"] = std::move(Locations);
}

static Array serializeRoots(const std::vector<SystemRoot> &Roots) {
  Array Result;
  for (const SystemRoot &R : Roots)
    Result.push_back(Object{{"path", R.Path}, {"kind", toString(R.Kind)}});
  return Result;
}

static Object serializeObligation(const Obligation &O,
                                  JSONFormat::EntityIdToJSONFn ToJSON) {
  Object Obj{{keys::Category, toString(O.Category)}};
  serializeFile(Obj, O.File);
  Obj[keys::Line] = O.Line;
  Obj[keys::Column] = O.Column;
  if (O.Ordinal)
    Obj[keys::Ordinal] = O.Ordinal;
  if (O.By != Mechanism::None && O.By != Mechanism::Exported)
    Obj["by"] = toString(O.By);
  if (O.By == Mechanism::Exported && O.Export != ExportKind::Argument)
    Obj[keys::Export] = toString(O.Export);
  if (O.Param)
    Obj[keys::Param] = serializeParam(*O.Param);
  serializeConditional(Obj, O.Conditional);
  serializeExpansion(Obj, O.Expansion);
  if (O.Trusts)
    Obj["trusts"] = ToJSON(*O.Trusts);
  return Obj;
}

static auto obligationKey(const Obligation &O) {
  return std::tie(O.File, O.Line, O.Column, O.Expansion, O.Ordinal, O.Category);
}

/// Writes \p Obligations but those \p Counted, sorted by key, so that the
/// order of \p Obligations does not matter.
static Array
serializeObligations(const std::vector<Obligation> &Obligations,
                     llvm::function_ref<bool(const Obligation &)> Counted,
                     JSONFormat::EntityIdToJSONFn ToJSON) {
  std::vector<const Obligation *> Sorted;
  for (const Obligation &O : Obligations)
    if (!Counted(O))
      Sorted.push_back(&O);
  llvm::stable_sort(Sorted, [](const Obligation *L, const Obligation *R) {
    return obligationKey(*L) < obligationKey(*R);
  });
  Array Result;
  for (const Obligation *O : Sorted)
    Result.push_back(serializeObligation(*O, ToJSON));
  return Result;
}

/// Writes what a call knows about its argument \p A but its parameter.
static Object serializeArgument(const CallArgument &A,
                                JSONFormat::EntityIdToJSONFn ToJSON) {
  Object Arg;
  if (A.Lifetime != Mechanism::None)
    Arg[keys::Lifetime] = toString(A.Lifetime);
  if (A.Owner)
    Arg[keys::LifetimeOwner] = ToJSON(*A.Owner);
  serializeConditional(Arg, A.Conditional);
  if (A.Escape != Mechanism::None)
    Arg[keys::Escape] = toString(A.Escape);
  if (A.Opaque != Mechanism::None)
    Arg[keys::OpaqueBy] = toString(A.Opaque);
  if (A.Into != Mechanism::None)
    Arg[keys::Into] = toString(A.Into);
  if (A.Forwards)
    Arg[keys::Forwards] = serializeParam(*A.Forwards);
  if (A.ForwardsOpaque)
    Arg[keys::Opaque] = true;
  if (A.ForwardsLocal)
    Arg[keys::ForwardsLocal] = true;
  if (A.ForwardsView)
    Arg[keys::ForwardsView] = true;
  if (!A.ForwardsAlso.empty()) {
    Array Also;
    for (unsigned P : A.ForwardsAlso)
      Also.push_back(serializeParam(P));
    Arg[keys::ForwardsAlso] = std::move(Also);
  }
  if (A.IfUnknown)
    Arg[keys::Unknown] = toString(*A.IfUnknown);
  if (A.NoEscape)
    Arg[keys::NoEscape] = ToJSON(*A.NoEscape);
  return Arg;
}

/// \returns the argument \p Arg, its parameter written if need be, as its
/// code if it has one: the parameter it forwards if it only forwards it, or
/// "own" if it only has its into ("own-storage").
static Value compactArgument(Object Arg) {
  if (Arg.size() == 1) {
    if (Value *Forwards = Arg.get(keys::Forwards))
      return std::move(*Forwards);
    if (Arg.get(keys::Into))
      return OwnStorageCode;
  }
  return Arg;
}

/// \returns the slot of ExportCounts of the obligation \p O exported by the
/// function \p D, unless it is not exported or stays located: an Escape
/// obligation exported as the very value of a parameter declared `noescape`,
/// which the whole-program step charges in the body if the annotation is
/// trusted.
static std::optional<ExportCounts::Slot>
getCountedSlot(const Obligation &O,
               const std::optional<FunctionDefinition> &D) {
  if (O.By != Mechanism::Exported)
    return std::nullopt;
  if (O.Category == ObligationCategory::Escape &&
      O.Export == ExportKind::Argument && D &&
      llvm::any_of(D->Annotations, [&](const CheckedAnnotation &A) {
        return A.Kind == AnnotationKind::NoEscape && A.Param == *O.Param;
      }))
    return std::nullopt;
  return ExportCounts::getSlot(O.Category, O.Export);
}

/// Writes the slots of \p Row into \p Obj, each by its name, with a count
/// of 1.
static void serializeCounts(Object &Obj, const ExportCounts &Row) {
  for (unsigned I = 0; I < ExportCounts::NumSlots; ++I) {
    auto S = static_cast<ExportCounts::Slot>(I);
    if (Row[S])
      Obj[ExportCounts::getName(S)] = 1;
  }
}

static Object serialize(const EntitySummary &S,
                        JSONFormat::EntityIdToJSONFn ToJSON) {
  const auto &Summary = static_cast<const UnsafetyScoreEntitySummary &>(S);
  if (Summary.FilePath)
    return Object{{"path", *Summary.FilePath}};
  // The only file of a function, written as the file of its definition.
  bool FilesInDefinition = Summary.Files.size() == 1 && Summary.Definition;
  Array Files;
  for (EntityId F : Summary.Files)
    Files.push_back(ToJSON(F));
  std::map<unsigned, ExportCounts> For = Summary.ExportedFor;
  for (const Obligation &O : Summary.Obligations)
    if (std::optional<ExportCounts::Slot> Slot =
            getCountedSlot(O, Summary.Definition))
      For[*O.Param][*Slot] = true;
  Object Result;
  Array Obligations = serializeObligations(
      Summary.Obligations,
      [&](const Obligation &O) {
        return getCountedSlot(O, Summary.Definition).has_value();
      },
      ToJSON);
  if (!Obligations.empty())
    Result[keys::Obligations] = std::move(Obligations);
  if (!FilesInDefinition && !Files.empty())
    Result[keys::Files] = std::move(Files);
  Array Counts;
  for (const auto &[Param, Row] : For) {
    Object Obj{{keys::Param, serializeParam(Param)}};
    serializeCounts(Obj, Row);
    Counts.push_back(std::move(Obj));
  }
  if (!Counts.empty())
    Result[keys::ExportCounts] = std::move(Counts);

  Array Calls;
  for (const CallSite &C : Summary.Calls) {
    Object Obj{{keys::Line, C.Line}, {keys::Column, C.Column}};
    if (C.Kind != CallKind::Direct)
      Obj["kind"] = toString(C.Kind);
    serializeFile(Obj, C.File);
    if (C.Callee)
      Obj[keys::Callee] = ToJSON(*C.Callee);
    if (C.Ordinal)
      Obj[keys::Ordinal] = C.Ordinal;
    serializeExpansion(Obj, C.Expansion);
    Array Args;
    for (const CallArgument &A : C.Arguments) {
      Object Arg = serializeArgument(A, ToJSON);
      if (A.Param == ImplicitObjectParam) {
        Obj[keys::This] = compactArgument(std::move(Arg));
        continue;
      }
      if (A.Param != Args.size())
        Arg[keys::Param] = A.Param;
      Args.push_back(compactArgument(std::move(Arg)));
    }
    if (!Args.empty())
      Obj[keys::Args] = std::move(Args);
    Calls.push_back(std::move(Obj));
  }
  if (!Calls.empty())
    Result[keys::Calls] = std::move(Calls);

  Array AddressTaken;
  for (EntityId Id : Summary.AddressTaken)
    AddressTaken.push_back(ToJSON(Id));
  if (!AddressTaken.empty())
    Result["address_taken"] = std::move(AddressTaken);

  if (const std::optional<DeclarationLocation> &D = Summary.OwnerInvariant) {
    Object Obj;
    serializeLocation(Obj, *D);
    serializeElsewhere(Obj, Summary.OwnerInvariantElsewhere);
    Result["owner_invariant"] = std::move(Obj);
  }

  Array Trusted;
  for (const TrustedDeclaration &D : Summary.TrustedDeclarations) {
    Object Obj{{"decl", ToJSON(D.Decl)}};
    if (D.Internal)
      Obj["internal"] = true;
    if (D.Holder)
      Obj["holder"] = true;
    serializeLocation(Obj, D.At);
    Trusted.push_back(std::move(Obj));
  }
  if (!Trusted.empty())
    Result["trusted_declarations"] = std::move(Trusted);

  if (const std::optional<FunctionDefinition> &D = Summary.Definition) {
    Object Def{{keys::Line, D->Line}, {keys::Column, D->Column}};
    if (FilesInDefinition)
      Def[keys::File] = ToJSON(Summary.Files[0]);
    else
      serializeFile(Def, D->File);
    if (D->Vis != FunctionVisibility::Discardable)
      Def["visibility"] = toString(D->Vis);
    serializeExpansion(Def, D->Expansion);
    if (D->Virtual)
      Def["virtual"] = true;
    if (D->LifetimeVouched)
      Def[keys::LifetimeVouched] = true;
    if (D->NonNullReturn)
      Def["nonnull_return"] = true;
    Array Annotations;
    for (const CheckedAnnotation &A : D->Annotations)
      Annotations.push_back(serializeAnnotation(A));
    if (!Annotations.empty())
      Def["annotations"] = std::move(Annotations);
    serializeElsewhere(Def, D->Elsewhere);
    Result[keys::Definition] = std::move(Def);
  }
  if (Summary.Internal)
    Result["internal"] = true;
  if (const std::optional<TranslationUnitFacts> &TU = Summary.TranslationUnit) {
    Object Facts{{"system_roots", serializeRoots(TU->SystemRoots)}};
    if (TU->SignedOverflowDefined)
      Facts["wrapv"] = true;
    if (TU->RelaxedAliasing)
      Facts["no_strict_aliasing"] = true;
    if (!TU->ExtractionConfig.empty())
      Facts["config"] = TU->ExtractionConfig;
    Result["translation_unit"] = std::move(Facts);
  }
  return Result;
}

static void serializeLocation(Object &Obj, const ChargeLocation &L) {
  Obj[keys::File] = L.File;
  Obj[keys::Line] = L.Line;
  Obj[keys::Column] = L.Column;
  serializeExpansion(Obj, L.Expansion);
  if (L.Ordinal)
    Obj[keys::Ordinal] = L.Ordinal;
}

static Object serializeCharge(const ChargedObligation &C,
                              JSONFormat::EntityIdToJSONFn ToJSON) {
  Object Obj;
  if (C.Origin != ChargeOrigin::Body)
    Obj["origin"] = toString(C.Origin);
  serializeLocation(Obj, C.At);
  switch (C.Origin) {
  case ChargeOrigin::Body:
    Obj[keys::Category] = toString(C.Category);
    if (C.By != Mechanism::None)
      Obj["by"] = toString(C.By);
    serializeConditional(Obj, C.Conditional);
    if (C.Trusts)
      Obj["trusts"] = ToJSON(*C.Trusts);
    break;
  case ChargeOrigin::Call:
    if (C.LifetimeBy != Mechanism::None)
      Obj[keys::Lifetime] = toString(C.LifetimeBy);
    if (C.LifetimeTrusts)
      Obj[keys::LifetimeOwner] = ToJSON(*C.LifetimeTrusts);
    serializeConditional(Obj, C.Conditional);
    if (C.EscapeBy != Mechanism::None)
      Obj[keys::Escape] = toString(C.EscapeBy);
    if (C.Trusts)
      Obj["trusts"] = ToJSON(*C.Trusts);
    if (C.IntoBy != Mechanism::None)
      Obj[keys::Into] = toString(C.IntoBy);
    if (C.OpaqueBy != Mechanism::None)
      Obj[keys::OpaqueBy] = toString(C.OpaqueBy);
    if (C.Forwards)
      Obj[keys::Forwards] = *C.Forwards;
    [[fallthrough]];
  case ChargeOrigin::BodyFallback:
  case ChargeOrigin::ApiFallback:
    if (C.Param)
      Obj[keys::Param] = *C.Param;
    Obj["counts"] = C.Counts;
    if (llvm::any_of(C.Roots, [](std::optional<unsigned> S) { return S; })) {
      Object Roots;
      for (auto [I, S] : llvm::enumerate(RootedSlots))
        if (C.Roots[I])
          Roots[ExportCounts::getName(S)] = *C.Roots[I];
      Obj["roots"] = std::move(Roots);
    }
    break;
  case ChargeOrigin::IndirectCall:
    break;
  }
  if (C.Callee)
    Obj[keys::Callee] = ToJSON(*C.Callee);
  if (C.Owners)
    Obj["owners"] = *C.Owners;
  return Obj;
}

static Object serializeEntity(const ChargedEntity &E,
                              JSONFormat::EntityIdToJSONFn ToJSON) {
  Object Obj{{"id", ToJSON(E.Id)}};
  if (E.File)
    Obj[keys::File] = *E.File;
  if (E.Internal)
    Obj["internal"] = true;
  if (E.Defined)
    Obj["defined"] = true;
  if (E.OwnerInvariant) {
    Object At;
    serializeLocation(At, *E.OwnerInvariant);
    Obj["owner_invariant"] = std::move(At);
  }
  if (E.TrustedAt) {
    Object At;
    serializeLocation(At, *E.TrustedAt);
    Obj["trusted_at"] = std::move(At);
    if (E.TrustedHolder)
      Obj["trusted_holder"] = true;
  }
  return Obj;
}

/// Writes \p R one element at a time: a result can be too large to hold as
/// one JSON value. The keys are written in sorted order, as printing a JSON
/// value does.
static void writeResult(const UnsafetyScoreResult &R, llvm::json::OStream &J,
                        JSONFormat::EntityIdToJSONFn ToJSON) {
  J.object([&] {
    if (!R.Annotations.empty()) {
      J.attributeArray("annotations", [&] {
        for (const AnnotationRecord &A : R.Annotations) {
          Object Obj = serializeAnnotation(A.Annotation);
          Obj["function"] = ToJSON(A.Function);
          serializeLocation(Obj, A.At);
          J.value(std::move(Obj));
        }
      });
    }
    J.attributeArray("charges", [&] {
      for (const ChargedObligation &C : R.Charges)
        J.value(serializeCharge(C, ToJSON));
    });
    J.attributeArray("counts", [&] {
      for (const ExportCounts &Row : R.Counts) {
        Object Obj;
        serializeCounts(Obj, Row);
        J.value(std::move(Obj));
      }
    });
    J.attributeArray("entities", [&] {
      for (const ChargedEntity &E : R.Entities)
        J.value(serializeEntity(E, ToJSON));
    });
    if (!R.ExtractionConfigs.empty())
      J.attributeObject("extraction_configs", [&] {
        for (const auto &[Fingerprint, Count] : R.ExtractionConfigs)
          J.attribute(Fingerprint, Count);
      });
    J.attributeArray("files", [&] {
      for (const std::string &F : R.Files)
        J.value(F);
    });
    J.attributeArray("owners", [&] {
      for (const std::vector<EntityId> &Set : R.Owners) {
        J.array([&] {
          for (EntityId Id : Set)
            J.value(ToJSON(Id));
        });
      }
    });
    if (!R.SystemRoots.empty()) {
      J.attributeArray("system_roots", [&] {
        for (const SystemRootSet &S : R.SystemRoots)
          J.value(Object{{"roots", serializeRoots(S.Roots)},
                         {"translation_units", S.TranslationUnits}});
      });
    }
    if (R.SignedOverflowDefined)
      J.attribute("wrapv_translation_units", R.SignedOverflowDefined);
    if (R.RelaxedAliasing)
      J.attribute("no_strict_aliasing_translation_units", R.RelaxedAliasing);
  });
}

//===----------------------------------------------------------------------===//
// Reading
//===----------------------------------------------------------------------===//

/// Reads the unsigned integer \p V: llvm::json's fromJSON for unsigned
/// truncates what does not fit (-1 would be the implicit object parameter).
static bool readUnsigned(const Value &V, unsigned &Out, Path P) {
  std::optional<int64_t> I = V.getAsInteger();
  if (!I || *I < 0 || *I > std::numeric_limits<unsigned>::max()) {
    P.report("expected unsigned integer");
    return false;
  }
  Out = static_cast<unsigned>(*I);
  return true;
}

namespace clang::ssaf {
// The enumerators by name, for llvm::json::ObjectMapper (found by
// argument-dependent lookup).
template <typename E>
static bool readName(const Value &V, E &Out, Path P,
                     std::optional<E> (*FromName)(llvm::StringRef)) {
  std::optional<llvm::StringRef> Name = V.getAsString();
  std::optional<E> Read = Name ? FromName(*Name) : std::nullopt;
  if (!Read) {
    P.report("expected a known name");
    return false;
  }
  Out = *Read;
  return true;
}
static bool fromJSON(const Value &V, ObligationCategory &Out, Path P) {
  return readName(V, Out, P, categoryFromString);
}
static bool fromJSON(const Value &V, Mechanism &Out, Path P) {
  return readName(V, Out, P, mechanismFromString);
}
static bool fromJSON(const Value &V, ExportKind &Out, Path P) {
  return readName(V, Out, P, exportKindFromString);
}
static bool fromJSON(const Value &V, CallKind &Out, Path P) {
  return readName(V, Out, P, callKindFromString);
}
static bool fromJSON(const Value &V, UnknownArgument &Out, Path P) {
  return readName(V, Out, P, unknownArgumentFromString);
}
static bool fromJSON(const Value &V, FunctionVisibility &Out, Path P) {
  return readName(V, Out, P, visibilityFromString);
}
static bool fromJSON(const Value &V, SystemRootKind &Out, Path P) {
  return readName(V, Out, P, systemRootKindFromString);
}
static bool fromJSON(const Value &V, AnnotationKind &Out, Path P) {
  return readName(V, Out, P, annotationKindFromString);
}
static bool fromJSON(const Value &V, ChargeOrigin &Out, Path P) {
  return readName(V, Out, P, chargeOriginFromString);
}

static bool fromJSON(const Value &V, SystemRoot &Out, Path P) {
  ObjectMapper O(V, P);
  return O && O.map("path", Out.Path) && O.map("kind", Out.Kind);
}

static bool fromJSON(const Value &V, CheckedAnnotation &Out, Path P) {
  ObjectMapper O(V, P);
  if (!O || !O.map("kind", Out.Kind))
    return false;
  const Value *Param = V.getAsObject()->get(keys::Param);
  if (!Param) {
    P.field(keys::Param).report("missing value");
    return false;
  }
  return readUnsigned(*Param, Out.Param, P.field(keys::Param)) &&
         O.mapOptional("trusted", Out.Trusted) &&
         O.mapOptional("reason", Out.Reason) &&
         O.mapOptional("param_name", Out.ParamName);
}
} // namespace clang::ssaf

/// Reads the value at \p Key of \p Obj into \p Out, if there is one, as
/// ObjectMapper::mapOptional does for a JSON value.
template <typename T>
static bool mapOptional(const Object &Obj, llvm::StringLiteral Key, T &Out,
                        Path P) {
  const Value *V = Obj.get(Key);
  return !V || fromJSON(*V, Out, P.field(Key));
}

/// Reads the unsigned integer at \p Key of \p Obj, which it must have.
static bool mapUnsigned(const Object &Obj, llvm::StringLiteral Key,
                        unsigned &Out, Path P) {
  if (const Value *V = Obj.get(Key))
    return readUnsigned(*V, Out, P.field(Key));
  P.field(Key).report("missing value");
  return false;
}

/// Reads the unsigned integer at \p Key of \p Obj, if it has one.
template <typename T>
static bool mapOptionalUnsigned(const Object &Obj, llvm::StringLiteral Key,
                                T &Out, Path P) {
  const Value *V = Obj.get(Key);
  if (!V)
    return true;
  unsigned N = 0;
  if (!readUnsigned(*V, N, P.field(Key)))
    return false;
  Out = N;
  return true;
}

/// Reads the line, column and ordinal (if any) of \p Obj.
static bool mapPosition(const Object &Obj, unsigned &Line, unsigned &Column,
                        unsigned *Ordinal, Path P) {
  return mapUnsigned(Obj, keys::Line, Line, P) &&
         mapUnsigned(Obj, keys::Column, Column, P) &&
         (!Ordinal || mapOptionalUnsigned(Obj, keys::Ordinal, *Ordinal, P));
}

/// Reads at \p Key of \p Obj, if there is one, an index into a table of
/// \p Size entries.
static bool mapIndex(const Object &Obj, llvm::StringLiteral Key, size_t Size,
                     std::optional<unsigned> &Out, Path P) {
  const Value *V = Obj.get(Key);
  if (!V)
    return true;
  std::optional<int64_t> I = V->getAsInteger();
  if (!I || *I < 0 || static_cast<uint64_t>(*I) >= Size) {
    P.field(Key).report("expected an index into its table");
    return false;
  }
  Out = static_cast<unsigned>(*I);
  return true;
}

/// Reads the index of a file of \p Obj into \p Out, 0 if there is none: an
/// index into the \p NumFiles files of a summary or a result.
static bool mapFile(const Object &Obj, size_t NumFiles, unsigned &Out, Path P) {
  std::optional<unsigned> File;
  if (!mapIndex(Obj, keys::File, NumFiles, File, P))
    return false;
  if (!File && !NumFiles) {
    P.report("expected a location in a summary or result with files");
    return false;
  }
  Out = File.value_or(0);
  return true;
}

/// Reads the expansion key of \p Obj, written in hexadecimal, if it has one.
static bool mapExpansion(const Object &Obj, uint64_t &Out, Path P) {
  const Value *V = Obj.get(keys::Expansion);
  if (!V)
    return true;
  std::optional<llvm::StringRef> Hex = V->getAsString();
  if (!Hex || Hex->getAsInteger(16, Out)) {
    P.field(keys::Expansion).report("expected hexadecimal digits");
    return false;
  }
  return true;
}

/// Reads the parameter \p V written by serializeParam.
static bool readParam(const Value &V, unsigned &Out, Path P) {
  if (V.getAsString() == "this") {
    Out = ImplicitObjectParam;
    return true;
  }
  return readUnsigned(V, Out, P);
}

static bool mapParam(const Object &Obj, llvm::StringLiteral Key,
                     std::optional<unsigned> &Out, Path P) {
  const Value *V = Obj.get(Key);
  return !V || readParam(*V, Out.emplace(), P.field(Key));
}

/// Reads what conditional mechanisms decide, at key "if" of \p Obj.
static bool mapConditional(const Object &Obj,
                           std::vector<ConditionalVerdict> &Out, Path P) {
  const Value *V = Obj.get("if");
  if (!V)
    return true;
  Path IfPath = P.field("if");
  const Object *If = V->getAsObject();
  if (!If) {
    IfPath.report("expected an object");
    return false;
  }
  for (const auto &[Name, Verdict] : *If) {
    std::optional<Mechanism> M = mechanismFromString(Name);
    if (!M || !isConditional(*M)) {
      IfPath.field(Name).report("expected a conditional mechanism");
      return false;
    }
    addConditionalVerdict(Out, *M);
  }
  return true;
}

/// Reads the slots of the row of counts \p Obj (all its keys but \p Skip)
/// into \p Row: a slot is set by a positive count.
static bool readSlots(const Object &Obj, ExportCounts &Row, Path P,
                      llvm::StringRef Skip = "") {
  for (const auto &[Key, Count] : Obj) {
    if (llvm::StringRef(Key) == Skip)
      continue;
    std::optional<ExportCounts::Slot> Slot = ExportCounts::slotFromName(Key);
    std::optional<int64_t> N = Count.getAsInteger();
    if (!Slot || !N) {
      P.field(Key).report("expected the count of an export slot");
      return false;
    }
    Row[*Slot] = *N > 0;
  }
  return true;
}

namespace {

/// Reads the records of summaries and results, each from its JSON value,
/// reporting the first error at its path.
class Reader {
public:
  explicit Reader(JSONFormat::EntityIdFromJSONFn FromJSON)
      : FromJSON(FromJSON) {}

  /// Reads the entity id \p V, which the id table of the file must have.
  std::optional<EntityId> id(const Value &V, Path P) const {
    if (const Object *Obj = V.getAsObject()) {
      llvm::Expected<EntityId> Id = FromJSON(*Obj);
      if (Id)
        return *Id;
      llvm::consumeError(Id.takeError());
    }
    P.report("expected an entity id of the file");
    return std::nullopt;
  }

  bool mapId(const Object &Obj, llvm::StringLiteral Key,
             std::optional<EntityId> &Out, Path P) const {
    const Value *V = Obj.get(Key);
    return !V || (Out = id(*V, P.field(Key)));
  }

  std::optional<EntityId> requiredId(const Object &Obj, llvm::StringLiteral Key,
                                     Path P) const {
    if (const Value *V = Obj.get(Key))
      return id(*V, P.field(Key));
    P.field(Key).report("missing value");
    return std::nullopt;
  }

  /// Reads an array of entity ids.
  bool ids(const Value &V, std::vector<EntityId> &Out, Path P) const {
    const Array *A = V.getAsArray();
    if (!A) {
      P.report("expected an array");
      return false;
    }
    for (auto [I, Element] : llvm::enumerate(*A)) {
      std::optional<EntityId> Id = id(Element, P.index(I));
      if (!Id)
        return false;
      Out.push_back(*Id);
    }
    return true;
  }

  bool location(const Value &V, size_t NumFiles, DeclarationLocation &L,
                Path P) const {
    ObjectMapper O(V, P);
    return O && mapPosition(*V.getAsObject(), L.Line, L.Column, nullptr, P) &&
           mapFile(*V.getAsObject(), NumFiles, L.File, P) &&
           mapExpansion(*V.getAsObject(), L.Expansion, P);
  }

  /// Reads the locations of copies in other files, at key "elsewhere" of
  /// \p Obj.
  bool elsewhere(const Object &Obj, size_t NumFiles,
                 std::vector<DeclarationLocation> &Out, Path P) const {
    const Value *V = Obj.get("elsewhere");
    if (!V)
      return true;
    Path ListPath = P.field("elsewhere");
    const Array *List = V->getAsArray();
    if (!List) {
      ListPath.report("expected an array");
      return false;
    }
    for (auto [I, At] : llvm::enumerate(*List))
      if (!location(At, NumFiles, Out.emplace_back(), ListPath.index(I)))
        return false;
    return true;
  }

  bool obligation(const Value &V, size_t NumFiles, Obligation &O,
                  Path P) const {
    ObjectMapper M(V, P);
    if (!M || !M.map(keys::Category, O.Category) ||
        !mapPosition(*V.getAsObject(), O.Line, O.Column, &O.Ordinal, P) ||
        !M.mapOptional("by", O.By) || !M.mapOptional(keys::Export, O.Export))
      return false;
    const Object &Obj = *V.getAsObject();
    if (!mapFile(Obj, NumFiles, O.File, P) ||
        !mapExpansion(Obj, O.Expansion, P) ||
        !mapParam(Obj, keys::Param, O.Param, P) ||
        !mapConditional(Obj, O.Conditional, P) ||
        !mapId(Obj, "trusts", O.Trusts, P))
      return false;
    // An exported obligation has its parameter instead of its "by"; the
    // whole-program step counts it in the slot of the parameter.
    if (O.Param)
      O.By = Mechanism::Exported;
    if (O.By == Mechanism::Exported &&
        (!O.Param || !isCallerOnly(O.Category))) {
      P.report("expected an export of a caller-only category, with its "
               "parameter");
      return false;
    }
    return true;
  }

  bool argument(const Value &V, unsigned Position, CallArgument &A,
                Path P) const {
    A.Param = Position;
    // The code of an argument (compactArgument).
    if (!V.getAsObject()) {
      if (V.getAsString() == OwnStorageCode) {
        A.Into = Mechanism::OwnStorage;
        return true;
      }
      return readParam(V, A.Forwards.emplace(), P);
    }
    ObjectMapper M(V, P);
    const Object &Obj = *V.getAsObject();
    if (!mapOptionalUnsigned(Obj, keys::Param, A.Param, P) ||
        !M.mapOptional(keys::Lifetime, A.Lifetime) ||
        !mapId(Obj, keys::LifetimeOwner, A.Owner, P) ||
        !mapConditional(Obj, A.Conditional, P) ||
        !M.mapOptional(keys::Escape, A.Escape) ||
        !M.mapOptional(keys::OpaqueBy, A.Opaque) ||
        !M.mapOptional(keys::Into, A.Into) ||
        !mapParam(Obj, keys::Forwards, A.Forwards, P) ||
        !M.mapOptional(keys::Opaque, A.ForwardsOpaque) ||
        !M.mapOptional(keys::ForwardsLocal, A.ForwardsLocal) ||
        !M.mapOptional(keys::ForwardsView, A.ForwardsView) ||
        !M.mapOptional(keys::Unknown, A.IfUnknown) ||
        !mapId(Obj, keys::NoEscape, A.NoEscape, P))
      return false;
    if (const Value *Also = Obj.get(keys::ForwardsAlso)) {
      Path AlsoPath = P.field(keys::ForwardsAlso);
      const Array *Params = Also->getAsArray();
      if (!Params) {
        AlsoPath.report("expected an array");
        return false;
      }
      for (auto [I, Param] : llvm::enumerate(*Params))
        if (!readParam(Param, A.ForwardsAlso.emplace_back(), AlsoPath.index(I)))
          return false;
      llvm::sort(A.ForwardsAlso);
    }
    return true;
  }

  bool call(const Value &V, size_t NumFiles, CallSite &C, Path P) const {
    ObjectMapper M(V, P);
    if (!M || !M.mapOptional("kind", C.Kind) ||
        !mapPosition(*V.getAsObject(), C.Line, C.Column, &C.Ordinal, P))
      return false;
    const Object &Obj = *V.getAsObject();
    if (!mapFile(Obj, NumFiles, C.File, P) ||
        !mapExpansion(Obj, C.Expansion, P) ||
        !mapId(Obj, keys::Callee, C.Callee, P))
      return false;
    // The whole-program step resolves a direct or virtual call by its callee.
    if (!C.Callee && C.Kind != CallKind::Indirect &&
        C.Kind != CallKind::Message) {
      P.field(keys::Callee).report("expected the callee of the call");
      return false;
    }
    if (const Value *Args = Obj.get(keys::Args)) {
      Path ArgsPath = P.field(keys::Args);
      const Array *List = Args->getAsArray();
      if (!List) {
        ArgsPath.report("expected an array");
        return false;
      }
      for (auto [I, Arg] : llvm::enumerate(*List))
        if (!argument(Arg, I, C.Arguments.emplace_back(), ArgsPath.index(I)))
          return false;
    }
    if (const Value *This = Obj.get(keys::This))
      if (!argument(*This, ImplicitObjectParam, C.Arguments.emplace_back(),
                    P.field(keys::This)))
        return false;
    // Merging copies of a call walks their arguments by parameter.
    llvm::stable_sort(C.Arguments,
                      [](const CallArgument &L, const CallArgument &R) {
                        return L.Param < R.Param;
                      });
    return true;
  }

  bool definition(const Value &V, size_t NumFiles, bool FileIsEntity,
                  FunctionDefinition &D, Path P) const {
    ObjectMapper M(V, P);
    D.Vis = FunctionVisibility::Discardable;
    if (!M || !mapPosition(*V.getAsObject(), D.Line, D.Column, nullptr, P) ||
        !M.mapOptional("visibility", D.Vis) ||
        !M.mapOptional("virtual", D.Virtual) ||
        !M.mapOptional(keys::LifetimeVouched, D.LifetimeVouched) ||
        !M.mapOptional("nonnull_return", D.NonNullReturn) ||
        !M.mapOptional("annotations", D.Annotations))
      return false;
    const Object &Obj = *V.getAsObject();
    if ((!FileIsEntity && !mapFile(Obj, NumFiles, D.File, P)) ||
        !mapExpansion(Obj, D.Expansion, P) ||
        !elsewhere(Obj, NumFiles, D.Elsewhere, P))
      return false;
    // Merging copies of a definition walks its annotations by key.
    llvm::stable_sort(D.Annotations, [](const CheckedAnnotation &L,
                                        const CheckedAnnotation &R) {
      return L.key() < R.key();
    });
    return true;
  }

  std::optional<TrustedDeclaration>
  trustedDeclaration(const Value &V, size_t NumFiles, Path P) const {
    ObjectMapper M(V, P);
    if (!M)
      return std::nullopt;
    std::optional<EntityId> Decl = requiredId(*V.getAsObject(), "decl", P);
    if (!Decl)
      return std::nullopt;
    TrustedDeclaration D{*Decl, false, {}, false};
    if (!M.mapOptional("internal", D.Internal) ||
        !M.mapOptional("holder", D.Holder) || !location(V, NumFiles, D.At, P))
      return std::nullopt;
    return D;
  }

private:
  JSONFormat::EntityIdFromJSONFn FromJSON;
};

} // namespace

/// Reads the array at \p Key of \p Obj, if it has one, each element with
/// \p Read.
template <typename T, typename ReadFn>
static bool mapArray(const Object &Obj, llvm::StringLiteral Key,
                     std::vector<T> &Out, Path P, ReadFn Read) {
  const Value *V = Obj.get(Key);
  if (!V)
    return true;
  Path ArrayPath = P.field(Key);
  const Array *A = V->getAsArray();
  if (!A) {
    ArrayPath.report("expected an array");
    return false;
  }
  for (auto [I, Element] : llvm::enumerate(*A))
    if (!Read(Element, Out.emplace_back(), ArrayPath.index(I)))
      return false;
  return true;
}

static bool readSummary(const Object &Data, const Reader &R,
                        UnsafetyScoreEntitySummary &S, Path P) {
  if (const Value *FilePath = Data.get("path"))
    return fromJSON(*FilePath, S.FilePath, P.field("path"));

  // The only file of a function is written as the file of its definition,
  // an entity id rather than an index.
  const Object *Def = Data.getObject(keys::Definition);
  const Value *DefFile = Def ? Def->get(keys::File) : nullptr;
  bool FileIsEntity = DefFile && DefFile->getAsObject();
  if (FileIsEntity) {
    std::optional<EntityId> Id =
        R.id(*DefFile, P.field(keys::Definition).field(keys::File));
    if (!Id)
      return false;
    S.Files.push_back(*Id);
  }
  if (const Value *Files = Data.get(keys::Files))
    if (!R.ids(*Files, S.Files, P.field(keys::Files)))
      return false;
  size_t NumFiles = S.Files.size();

  auto ReadObligation = [&](const Value &V, Obligation &O, Path At) {
    return R.obligation(V, NumFiles, O, At);
  };
  if (!mapArray(Data, keys::Obligations, S.Obligations, P, ReadObligation))
    return false;
  llvm::stable_sort(S.Obligations,
                    [](const Obligation &L, const Obligation &R) {
                      return obligationKey(L) < obligationKey(R);
                    });

  std::vector<ExportCounts> Rows;
  std::vector<unsigned> RowParams;
  auto ReadRow = [&](const Value &V, ExportCounts &Row, Path At) {
    const Object *Obj = V.getAsObject();
    if (!Obj) {
      At.report("expected an object");
      return false;
    }
    std::optional<unsigned> Param;
    if (!mapParam(*Obj, keys::Param, Param, At))
      return false;
    if (!Param) {
      At.field(keys::Param).report("missing value");
      return false;
    }
    RowParams.push_back(*Param);
    return readSlots(*Obj, Row, At, keys::Param);
  };
  if (!mapArray(Data, keys::ExportCounts, Rows, P, ReadRow))
    return false;
  for (auto [Param, Row] : llvm::zip_equal(RowParams, Rows))
    if (!Row.empty())
      S.ExportedFor[Param].add(Row);

  auto ReadCall = [&](const Value &V, CallSite &C, Path At) {
    return R.call(V, NumFiles, C, At);
  };
  if (!mapArray(Data, keys::Calls, S.Calls, P, ReadCall))
    return false;

  if (const Value *Taken = Data.get("address_taken")) {
    if (!R.ids(*Taken, S.AddressTaken, P.field("address_taken")))
      return false;
    llvm::sort(S.AddressTaken);
    S.AddressTaken.erase(llvm::unique(S.AddressTaken), S.AddressTaken.end());
  }

  if (const Value *Owner = Data.get("owner_invariant")) {
    Path OwnerPath = P.field("owner_invariant");
    if (!R.location(*Owner, NumFiles, S.OwnerInvariant.emplace(), OwnerPath) ||
        !R.elsewhere(*Owner->getAsObject(), NumFiles, S.OwnerInvariantElsewhere,
                     OwnerPath))
      return false;
  }

  if (const Value *Trusted = Data.get("trusted_declarations")) {
    Path ListPath = P.field("trusted_declarations");
    const Array *List = Trusted->getAsArray();
    if (!List) {
      ListPath.report("expected an array");
      return false;
    }
    for (auto [I, V] : llvm::enumerate(*List)) {
      std::optional<TrustedDeclaration> D =
          R.trustedDeclaration(V, NumFiles, ListPath.index(I));
      if (!D)
        return false;
      S.TrustedDeclarations.push_back(*D);
    }
  }
  // Written in any order (linking rewrites the entity ids in place); kept
  // sorted and unique, as extracted.
  llvm::sort(S.TrustedDeclarations);
  S.TrustedDeclarations.erase(llvm::unique(S.TrustedDeclarations),
                              S.TrustedDeclarations.end());

  if (Def && !R.definition(*Data.get(keys::Definition), NumFiles, FileIsEntity,
                           S.Definition.emplace(), P.field(keys::Definition)))
    return false;

  if (!mapOptional(Data, "internal", S.Internal, P))
    return false;
  if (const Value *TU = Data.get("translation_unit")) {
    ObjectMapper M(*TU, P.field("translation_unit"));
    TranslationUnitFacts &Facts = S.TranslationUnit.emplace();
    if (!M || !M.map("system_roots", Facts.SystemRoots) ||
        !M.mapOptional("wrapv", Facts.SignedOverflowDefined) ||
        !M.mapOptional("no_strict_aliasing", Facts.RelaxedAliasing) ||
        !M.mapOptional("config", Facts.ExtractionConfig))
      return false;
    // The whole-program step counts the translation units by their roots.
    llvm::sort(Facts.SystemRoots);
    Facts.SystemRoots.erase(llvm::unique(Facts.SystemRoots),
                            Facts.SystemRoots.end());
  }
  return true;
}

static llvm::Expected<std::unique_ptr<EntitySummary>>
deserialize(const Object &Data, EntityIdTable &,
            JSONFormat::EntityIdFromJSONFn FromJSON) {
  auto Summary = std::make_unique<UnsafetyScoreEntitySummary>();
  Path::Root Root("UnsafetyScore summary");
  if (!readSummary(Data, Reader(FromJSON), *Summary, Root))
    return Root.getError();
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

namespace {
struct UnsafetyScoreMerger final : EntitySummaryMerger {
  void merge(EntitySummary &Into, const EntitySummary &From) const override {
    mergeSummaries(static_cast<UnsafetyScoreEntitySummary &>(Into),
                   static_cast<const UnsafetyScoreEntitySummary &>(From));
  }

  // Each part of a summary is merged as a union, a maximum or a minimum,
  // and a merge first rewrites both summaries into the same form (files
  // sorted by entity, obligations and calls by key).
  bool isIdempotent() const override { return true; }
};
} // namespace

static EntitySummaryMergerRegistry::Add<UnsafetyScoreMerger>
    RegisterMerger(UnsafetyScoreEntitySummary::Name,
                   "Merges the UnsafetyScore summaries of an entity");

/// Reads the charge \p V of a result with \p NumFiles files, \p NumRows rows
/// of counts and \p NumOwners sets of owners.
static bool readCharge(const Value &V, const Reader &R, size_t NumFiles,
                       size_t NumRows, size_t NumOwners, ChargedObligation &C,
                       Path P) {
  ObjectMapper M(V, P);
  if (!M || !M.mapOptional("origin", C.Origin) ||
      !mapPosition(*V.getAsObject(), C.At.Line, C.At.Column, &C.At.Ordinal, P))
    return false;
  const Object &Obj = *V.getAsObject();
  std::optional<unsigned> File;
  if (!mapIndex(Obj, keys::File, NumFiles, File, P) ||
      !mapExpansion(Obj, C.At.Expansion, P) ||
      !mapIndex(Obj, "owners", NumOwners, C.Owners, P) ||
      !R.mapId(Obj, keys::Callee, C.Callee, P) ||
      !R.mapId(Obj, "trusts", C.Trusts, P))
    return false;
  if (!File) {
    P.field(keys::File).report("missing value");
    return false;
  }
  C.At.File = *File;
  switch (C.Origin) {
  case ChargeOrigin::Body:
    return M.map(keys::Category, C.Category) && M.mapOptional("by", C.By) &&
           mapConditional(Obj, C.Conditional, P);
  case ChargeOrigin::Call:
    if (!M.mapOptional(keys::Lifetime, C.LifetimeBy) ||
        !R.mapId(Obj, keys::LifetimeOwner, C.LifetimeTrusts, P) ||
        !mapConditional(Obj, C.Conditional, P) ||
        !M.mapOptional(keys::Escape, C.EscapeBy) ||
        !M.mapOptional(keys::Into, C.IntoBy) ||
        !M.mapOptional(keys::OpaqueBy, C.OpaqueBy) ||
        !mapOptionalUnsigned(Obj, keys::Forwards, C.Forwards, P))
      return false;
    [[fallthrough]];
  case ChargeOrigin::BodyFallback:
  case ChargeOrigin::ApiFallback: {
    std::optional<unsigned> Row;
    if (!mapOptionalUnsigned(Obj, keys::Param, C.Param, P) ||
        !mapIndex(Obj, "counts", NumRows, Row, P))
      return false;
    if (!Row) {
      P.field("counts").report("missing value");
      return false;
    }
    C.Counts = *Row;
    const Value *Roots = Obj.get("roots");
    if (!Roots)
      return true;
    Path RootsPath = P.field("roots");
    const Object *RootsObj = Roots->getAsObject();
    if (!RootsObj) {
      RootsPath.report("expected an object");
      return false;
    }
    for (const auto &[Key, Set] : *RootsObj) {
      // The rooted slots are named as their categories.
      std::optional<ObligationCategory> Cat = categoryFromString(Key);
      std::optional<unsigned> I = Cat ? getRootedSlot(*Cat) : std::nullopt;
      std::optional<int64_t> Index = Set.getAsInteger();
      if (!I || !Index || *Index < 0 ||
          static_cast<uint64_t>(*Index) >= NumOwners) {
        RootsPath.field(Key).report("expected an index into the owners");
        return false;
      }
      C.Roots[*I] = static_cast<unsigned>(*Index);
    }
    return true;
  }
  case ChargeOrigin::IndirectCall:
    return true;
  }
  llvm_unreachable("unknown ChargeOrigin");
}

static std::optional<ChargedEntity> readEntity(const Value &V, const Reader &R,
                                               size_t NumFiles, Path P) {
  ObjectMapper M(V, P);
  if (!M)
    return std::nullopt;
  const Object &Obj = *V.getAsObject();
  std::optional<EntityId> Id = R.requiredId(Obj, "id", P);
  if (!Id)
    return std::nullopt;
  ChargedEntity E{*Id, std::nullopt, false};
  if (!M.mapOptional("internal", E.Internal) ||
      !M.mapOptional("defined", E.Defined) ||
      !M.mapOptional("trusted_holder", E.TrustedHolder) ||
      !mapIndex(Obj, keys::File, NumFiles, E.File, P))
    return std::nullopt;
  for (auto [Key, Field] :
       {std::pair{llvm::StringLiteral("owner_invariant"), &E.OwnerInvariant},
        std::pair{llvm::StringLiteral("trusted_at"), &E.TrustedAt}})
    if (const Value *At = Obj.get(Key))
      if (!R.location(*At, NumFiles, Field->emplace(), P.field(Key)))
        return std::nullopt;
  return E;
}

/// Calls \p F with each element of the array at \p Key of a result split
/// into \p Obj and \p Raw, parsed one at a time if it is kept as text, and
/// its path, which is valid while \p F runs.
static llvm::Error
forEachElement(const Object &Obj, const JSONFormat::RawMembers &Raw,
               llvm::StringLiteral Key, bool Required,
               llvm::function_ref<bool(const Value &, Path)> F) {
  auto Read = [&](size_t I, const Value &Element) -> llvm::Error {
    Path::Root Root(Key);
    if (!F(Element, Path(Root).index(I)))
      return Root.getError();
    return llvm::Error::success();
  };
  if (std::optional<JSONFormat::LazyArray> A =
          JSONFormat::LazyArray::get(Obj, Raw, Key))
    return A->forEach(Read);
  if (!Obj.get(Key) && !Raw.Members.contains(Key) && !Required)
    return llvm::Error::success();
  return llvm::createStringError("expected an array at key '%s' of the result",
                                 Key.data());
}

static llvm::Expected<std::unique_ptr<AnalysisResult>>
deserializeResult(const Object &Obj, const JSONFormat::RawMembers &Raw,
                  JSONFormat::EntityIdFromJSONFn FromJSON) {
  auto Result = std::make_unique<UnsafetyScoreResult>();
  UnsafetyScoreResult &Res = *Result;
  Reader R(FromJSON);
  auto Files = [&](const Value &V, Path P) {
    return fromJSON(V, Res.Files.emplace_back(), P);
  };
  auto Counts = [&](const Value &V, Path P) {
    const Object *Row = V.getAsObject();
    if (!Row) {
      P.report("expected an object");
      return false;
    }
    return readSlots(*Row, Res.Counts.emplace_back(), P);
  };
  auto Owners = [&](const Value &V, Path P) {
    // Reports take the first owner of a charge.
    std::vector<EntityId> &Set = Res.Owners.emplace_back();
    if (!R.ids(V, Set, P))
      return false;
    if (Set.empty()) {
      P.report("expected a non-empty set of owners");
      return false;
    }
    return true;
  };
  auto Entities = [&](const Value &V, Path P) {
    std::optional<ChargedEntity> E = readEntity(V, R, Res.Files.size(), P);
    if (E)
      Res.Entities.push_back(std::move(*E));
    return E.has_value();
  };
  auto Charges = [&](const Value &V, Path P) {
    return readCharge(V, R, Res.Files.size(), Res.Counts.size(),
                      Res.Owners.size(), Res.Charges.emplace_back(), P);
  };
  auto SystemRoots = [&](const Value &V, Path P) {
    ObjectMapper M(V, P);
    SystemRootSet &S = Res.SystemRoots.emplace_back();
    return M && M.map("roots", S.Roots) &&
           mapUnsigned(*V.getAsObject(), "translation_units",
                       S.TranslationUnits, P);
  };
  auto Annotations = [&](const Value &V, Path P) {
    CheckedAnnotation A;
    DeclarationLocation At;
    if (!fromJSON(V, A, P) || !R.location(V, Res.Files.size(), At, P))
      return false;
    std::optional<EntityId> Function =
        R.requiredId(*V.getAsObject(), "function", P);
    if (Function)
      Res.Annotations.push_back({*Function, At, std::move(A)});
    return Function.has_value();
  };
  // In dependency order: each reads what the ones before it read.
  for (auto [Key, Required, Read] :
       {std::tuple{llvm::StringLiteral("files"), true,
                   llvm::function_ref<bool(const Value &, Path)>(Files)},
        std::tuple{llvm::StringLiteral("counts"), true,
                   llvm::function_ref<bool(const Value &, Path)>(Counts)},
        std::tuple{llvm::StringLiteral("owners"), true,
                   llvm::function_ref<bool(const Value &, Path)>(Owners)},
        std::tuple{llvm::StringLiteral("entities"), true,
                   llvm::function_ref<bool(const Value &, Path)>(Entities)},
        std::tuple{llvm::StringLiteral("charges"), true,
                   llvm::function_ref<bool(const Value &, Path)>(Charges)},
        std::tuple{llvm::StringLiteral("system_roots"), false,
                   llvm::function_ref<bool(const Value &, Path)>(SystemRoots)},
        std::tuple{llvm::StringLiteral("annotations"), false,
                   llvm::function_ref<bool(const Value &, Path)>(Annotations)}})
    if (llvm::Error Err = forEachElement(Obj, Raw, Key, Required, Read))
      return std::move(Err);
  // Reports look entities up by id, which must name one entity for the
  // lookup to be deterministic.
  llvm::sort(Res.Entities, [](const ChargedEntity &L, const ChargedEntity &R) {
    return L.Id < R.Id;
  });
  if (llvm::adjacent_find(Res.Entities,
                          [](const ChargedEntity &L, const ChargedEntity &R) {
                            return L.Id == R.Id;
                          }) != Res.Entities.end())
    return llvm::createStringError("expected the entities of the result to "
                                   "have unique ids");
  Path::Root Root("UnsafetyScoreResult");
  if (!mapOptional(Obj, "extraction_configs", Res.ExtractionConfigs, Root) ||
      !mapOptionalUnsigned(Obj, "wrapv_translation_units",
                           Res.SignedOverflowDefined, Root) ||
      !mapOptionalUnsigned(Obj, "no_strict_aliasing_translation_units",
                           Res.RelaxedAliasing, Root))
    return Root.getError();
  return std::move(Result);
}

static void writeResultHook(const AnalysisResult &R, llvm::json::OStream &J,
                            JSONFormat::EntityIdToJSONFn ToJSON) {
  writeResult(static_cast<const UnsafetyScoreResult &>(R), J, ToJSON);
}

// A result is written and read one element at a time (see writeResult): the
// large members are kept as text when it is read from a file.
static JSONFormat::AnalysisResultRegistry::Add<UnsafetyScoreResult>
    RegisterResult(nullptr, nullptr,
                   {writeResultHook,
                    deserializeResult,
                    {"annotations", "charges", "counts", "entities", "files",
                     "owners"}});

namespace clang::ssaf {
// NOLINTNEXTLINE(misc-use-internal-linkage)
volatile int UnsafetyScoreJSONFormatAnchorSource = 0;
} // namespace clang::ssaf
