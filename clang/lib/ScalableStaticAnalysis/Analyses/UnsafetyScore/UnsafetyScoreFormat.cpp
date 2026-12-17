//===- UnsafetyScoreFormat.cpp --------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// JSON serialization of UnsafetyScoreEntitySummary, and of the whole-program
// results of UnsafetyScoreAnalysis.h (see below).
//
// The keys that summaries have most often are short; values stay words
// (categories, mechanisms, kinds), as do the keys of what is rare:
//
//   key   for              key   for              key   for
//   fs    files            k     category         a     args
//   o     obligations      p     param            t     this
//   x     calls            ec    export counts    fw    forwards
//   d     definition       ex    export           op    opaque
//   fi    file             f     callee           u     unknown
//   l     line             n     ordinal          lt    lifetime
//   c     column           ne    noescape         es    escape
//   e     expansion        lv    lifetime vouched in    into
//   rp    reported         lc    local            fa    forwards also
//   oq    opaque (what decides the Opaque exports)
//
// The whole-program result uses the same keys for what it shares with
// summaries (locations, "f", "p", "k", "fw", "lt", "es", "in", "oq", "rp"),
// and words for the rest. The comments below name keys by what they stand for.
//
// A summary:
//
//   {"fs": [<entity id>, <entity id>],
//    "o": [{"k": "null", "l": 3, "c": 5, "n": 1, "by": "known-non-null"},
//          {"k": "null", "fi": 1, "l": 4, "c": 9, "by": "sanitizer"},
//          {"k": "escape", "l": 6, "c": 7, "p": 0}],
//    "ec": [{"p": 0, "lifetime": 2, "bounds": 1},
//           {"p": "this", "escape-into": 1}],
//    "x": [{"f": <entity id>, "l": 4, "c": 3, "n": 1,
//           "a": [{"lt": "lifetime-safety", "es": "static-storage",
//                  "in": "own-storage", "fw": 1},
//                 0, {"p": 3, "fw": "this"}],
//           "t": "own"},
//          {"kind": "virtual", "f": <entity id>, "l": 9, "c": 5,
//           "a": [{"u": "pointer", "ne": <entity id>}],
//           "t": {"u": "reference"}}],
//    "address_taken": [<entity id>],
//    "owner_invariant": {"l": 1, "c": 21},
//    "trusted_declarations": [{"decl": <entity id>, "l": 2, "c": 6}],
//    "d": {"l": 1, "c": 5, "visibility": "external", "virtual": true,
//          "annotations": [{"kind": "noescape", "p": 0,
//                           "param_name": "p"}]},
//    "internal": true}
//
// and the summary of the marker entity of a translation unit
// (TranslationUnitMarkerUSR) has nothing but
//
//   {"translation_unit": {"system_roots": [
//      {"path": "/path/sdk", "kind": "sysroot"},
//      {"path": "/path/toolchain/include", "kind": "builtin"}],
//    "wrapv": true, "no_strict_aliasing": true}}
//
// its system roots (TranslationUnitFacts) sorted by path and unique, each
// with its kind ("sysroot", "builtin", "toolchain-libcxx", "driver",
// "given"), "wrapv": true if signed overflow is defined, "no_strict_aliasing":
// true if the aliasing rules are dropped, and the fingerprint
// of its extraction configuration as "config" (each omitted when none).
//
// The summary of the entity of a file (FileEntityUSRPrefix) has nothing but
//
//   {"path": "/path/a.cpp"}
//
// and the files of the other summaries list the entities of the files they
// refer to, unique, so that each path is written once for a translation
// unit (and for a link unit, whose linker merges the entities of a file;
// their paths must be the same). A summary still has its own list, as the
// summaries of an entity that several translation units have are merged
// by the linker without the marker of their translation units. The files
// and the obligations are omitted when empty, like every array of a summary,
// and the reader reads a missing one as empty.
//
// A parameter (param, forwards) is its
// index, or "this" for the implicit object (ImplicitObjectParam). (The
// whole-program result below still writes ImplicitObjectParam as
// 4294967295, and an annotation's param is always an index.)
//
// An entry of the obligations is one obligation: its category, location
// and ordinal (omitted when zero). Both the writer and the reader sort them
// by key, so a summary does not depend on the order in which its
// obligations were found.
//
// "by" is omitted when nothing decided the
// verdict, i.e. the obligation is unsafe. An exported obligation has how it
// is exported as its export unless it is "argument", and the parameter it
// depends on as its param; its "by": "exported" is omitted, as only an
// exported obligation has either key. A Null or
// Lifetime obligation decided by "owner-invariant" names the owner class it
// trusts as "trusts" (Obligation::Trusts), a Null obligation decided by
// "unchecked-annotation" the declaration it trusts, and one decided by
// "configured" or "configured-trap" the class of the extraction
// configuration it trusts; nothing else has it.
// A Lifetime obligation of a use the lifetime safety analysis reports has
// which report it is as its reported, "dangling" or "invalidated"
// (Obligation::Reported; omitted for the others).
//
// Exported obligations are counted rather than located, as the
// whole-program step only counts them (the calls are where they are
// charged): "ec" (omitted when empty) has a row for each parameter, "p",
// with the count of each slot of ExportCounts by its name ("lifetime",
// "lifetime-opaque", "bounds", "cast", "union", "escape", "escape-opaque",
// "escape-into"; omitted when 0), the rows
// sorted by parameter, and unique. The writer keeps at most one per slot
// (ExportCounts::capPerSlot), as the whole-program step does. An Escape
// obligation exported as the very value of a parameter declared `noescape`
// (with an annotation in the definition) stays located, an obligation with its
// param: the whole-program step charges it in the body if the annotation is
// trusted. Merged copies of an entity, which are the same code, keep the larger
// count of each slot, capped likewise.
//
// Everything is located by its file, the index of a file in the files
// (omitted when 0), line and column. A summary of a function (with a
// definition) that refers to one file only, as most do, has no files: the
// file of its definition is the entity of that file,
//
//   "d": {"fi": <entity id>, "l": 1, "c": 5}
//
// and every other location is in it; the reader rejects such a file listed in
// the files. A call is located as an obligation is.
// Its "kind" is omitted when "direct".
//
// What conditional mechanisms would decide, if they are in force, is listed
// (when "by" is omitted and there is any) as
//
//   "if": {"webkit-checked": "trapped", "webkit-ref-counted": "discharged"}
//
// mapping each mechanism to the verdict it decides.
// An argument lists them likewise when its lifetime is omitted or
// "lifetime-safety" (which only decides for a callee the analysis vouches
// for).
//
// An obligation, a call or a definition in a macro has its expansion key
// (Obligation::Expansion) as its expansion, 16 hexadecimal digits (a
// string: JSON numbers above 2^53 are not exact everywhere). "visibility"
// is omitted when "discardable" (the most frequent: inline functions and
// template instantiations), "virtual", lifetime vouched
// (FunctionDefinition::LifetimeVouched) and "nonnull_return"
// (FunctionDefinition::NonNullReturn) when false, the definition for a
// contributor that is not a function with a body. "annotations"
// (FunctionDefinition::Annotations), omitted when empty, are sorted by kind
// and parameter, each with "trusted": false and why as "reason" (omitted
// when unknown) if it is not trusted; their kind is "noescape",
// "lifetimebound" (whose param is 4294967295 for the implicit object
// parameter) or "boundary" (with the pattern matching it as "reason").
//
// A summary does not name its entity: reports decode the name from the USR
// of the entity (getReadableNameFromUSR in UnsafetyScoreReport.h), and its
// file is that of its definition. "internal" is omitted when false.
//
// Linking merges the copies of an entity without knowing the paths of the
// files (see mergeSummaries): where copies are defined or define an owner
// class in different files, the merged summary keeps the others as
// candidates, "elsewhere" in the definition and in "owner_invariant"
// (locations, one per file, sorted by file, none in the file of the
// location they are with; omitted when none, which is all but always). The
// whole-program step takes the first by path, line, column and expansion.
//
// The calls and "address_taken" are omitted when empty; so are, in a call,
// the callee for an indirect call, and the args, and in an argument every
// key that has its default value. A call only records the arguments it
// knows something about, so an argument has at least one of lifetime,
// "if", escape, "oq" (what decides its Opaque exports, CallArgument::Opaque;
// a charge of a call has it too, ChargedObligation::OpaqueBy), into,
// forwards (with opaque: true if it is only computed
// from the parameter, or, forwarding "this", if it is a part of the object,
// with "fa" the other parameters it may be computed from,
// CallArgument::ForwardsAlso; "lc": true if it may also be a value of the
// caller's own, CallArgument::ForwardsLocal; "vw": true if the parameter it
// forwards is a view, CallArgument::ForwardsView) and unknown
// (CallArgument::IfUnknown, what it passes a callee that may not be known:
// "pointer", "object" or "reference"; with it, noescape names the declaration
// whose `noescape` is trusted, CallArgument::NoEscape). A lifetime of
// "owner-invariant" comes with "lo", the owner class trusted
// (CallArgument::Owner; in a charge of a call,
// ChargedObligation::LifetimeTrusts). The arguments of a call
// are sorted by parameter: the args are those of explicit parameters, each with
// its param unless it is its position in the args (and the reader rejects a
// param that is), and this that of the implicit object, without param. An
// argument without param that only forwards a parameter is written as that
// parameter (`0` for {"fw": 0}, "this" for {"fw": "this"}), and one that
// only has into "own-storage" as "own"; the reader rejects the objects that
// have a code.
// "owner_invariant", omitted for a contributor that is not an owner class
// (UnsafetyScoreEntitySummary:: OwnerInvariant), is where the class is defined.
// "trusted_declarations" (TrustedDeclarations, omitted when empty, in any
// order, sorted when read) lists each declaration obligations trust unchecked
// as "decl", with its "name" (omitted when empty: reports name it from its
// entity), "internal" and "holder" (omitted when false) and
// where the contributor sees it, located as an obligation is. Entity ids are
// written as the JSON format writes them, so the linker can rewrite them.
//
//===----------------------------------------------------------------------===//

#include "SSAFAnalysesCommon.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScoreAnalysis.h"
#include "clang/ScalableStaticAnalysis/Core/EntityLinker/EntitySummaryMerger.h"
#include "clang/ScalableStaticAnalysis/Core/Serialization/JSONFormat.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/MathExtras.h"
#include <cassert>
#include <limits>
#include <map>
#include <tuple>

using namespace clang;
using namespace ssaf;
using Array = llvm::json::Array;
using Object = llvm::json::Object;

/// The short keys of the table in the file comment.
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
constexpr llvm::StringLiteral Reported = "rp";
} // namespace keys

/// The code of an argument that only has its into, "own-storage".
constexpr llvm::StringLiteral OwnStorageCode = "own";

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
static llvm::json::Value serializeParam(unsigned P) {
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
  for (const SystemRoot &R : Roots) {
    Result.push_back(Object{{"path", R.Path}, {"kind", toString(R.Kind)}});
  }
  return Result;
}

/// Reads the system roots \p V into \p Out: sorted by path and unique.
static llvm::Error readRoots(const llvm::json::Value &V,
                             std::vector<SystemRoot> &Out) {
  const Array *Roots = V.getAsArray();
  if (!Roots)
    return makeSawButExpectedError(V, "an array of system roots");
  for (const llvm::json::Value &RootValue : *Roots) {
    const Object *Obj = RootValue.getAsObject();
    if (!Obj)
      return makeSawButExpectedError(RootValue, "a system root object");
    SystemRoot R;
    std::optional<llvm::StringRef> Path = Obj->getString("path");
    if (!Path || Path->empty() || (!Out.empty() && Out.back().Path >= *Path))
      return makeSawButExpectedError(
          RootValue, "a non-empty 'path', the roots sorted by it and unique");
    R.Path = Path->str();
    std::optional<SystemRootKind> Kind;
    if (std::optional<llvm::StringRef> K = Obj->getString("kind"))
      Kind = systemRootKindFromString(*K);
    if (!Kind)
      return makeSawButExpectedError(RootValue, "a system root 'kind'");
    R.Kind = *Kind;
    Out.push_back(std::move(R));
  }
  return llvm::Error::success();
}

/// Writes the obligation \p O.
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
  if (O.Reported != ReportedUse::None)
    Obj[keys::Reported] = toString(O.Reported);
  return Obj;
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
    return std::tie(L->File, L->Line, L->Column, L->Expansion, L->Ordinal,
                    L->Category) < std::tie(R->File, R->Line, R->Column,
                                            R->Expansion, R->Ordinal,
                                            R->Category);
  });
  Array Result;
  for (const Obligation *O : Sorted)
    Result.push_back(serializeObligation(*O, ToJSON));
  return Result;
}

/// Counts are small: at most one per slot is charged
/// (ExportCounts::capPerSlot).
static llvm::Expected<uint64_t> readCount(const llvm::json::Value &V) {
  if (std::optional<int64_t> Int = V.getAsInteger(); Int && *Int > 0)
    return static_cast<uint64_t>(*Int);
  return makeSawButExpectedError(V, "a positive count");
}

static std::optional<ExportCounts::Slot> slotFromName(llvm::StringRef Name) {
  for (unsigned I = 0; I < ExportCounts::NumSlots; ++I)
    if (ExportCounts::getName(static_cast<ExportCounts::Slot>(I)) == Name)
      return static_cast<ExportCounts::Slot>(I);
  return std::nullopt;
}

/// Reads a row of counts \p V, which maps the name of each slot of
/// ExportCounts to its count, but for the keys \p Skip.
static llvm::Expected<ExportCounts>
readCounts(const llvm::json::Value &V,
           llvm::ArrayRef<llvm::StringRef> Skip = {}) {
  const Object *Obj = V.getAsObject();
  if (!Obj)
    return makeSawButExpectedError(V, "an object");
  ExportCounts Row;
  for (const auto &[Key, Value] : *Obj) {
    if (llvm::is_contained(Skip, llvm::StringRef(Key)))
      continue;
    std::optional<ExportCounts::Slot> Slot = slotFromName(Key);
    if (!Slot)
      return makeSawButExpectedError(
          *Obj, "a count of an export slot, not '%s'", Key.str().c_str());
    llvm::Expected<uint64_t> N = readCount(Value);
    if (!N)
      return N.takeError();
    Row[*Slot] = *N;
  }
  return Row;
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
static llvm::json::Value compactArgument(Object Arg) {
  if (Arg.size() == 1) {
    if (llvm::json::Value *Forwards = Arg.get(keys::Forwards))
      return std::move(*Forwards);
    if (Arg.get(keys::Into))
      return OwnStorageCode;
  }
  return Arg;
}

/// \returns the slot of ExportCounts that counts the obligation \p O
/// exported by the function \p D, unless it is not exported or stays
/// located: an Escape obligation exported as the very value of a parameter
/// declared `noescape`, which the whole-program step charges in the body if
/// the annotation is trusted.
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

/// Writes the row of counts \p Row into \p Obj, each slot by its name,
/// omitted when 0.
static void serializeCounts(Object &Obj, const ExportCounts &Row) {
  for (unsigned I = 0; I < ExportCounts::NumSlots; ++I) {
    auto S = static_cast<ExportCounts::Slot>(I);
    if (Row[S])
      Obj[ExportCounts::getName(S)] = static_cast<int64_t>(Row[S]);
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
  // The exported obligations, counted: at most one per slot, as the
  // whole-program step counts them (ExportCounts::capPerSlot).
  std::map<unsigned, ExportCounts> For = Summary.ExportedFor;
  for (const Obligation &O : Summary.Obligations)
    if (std::optional<ExportCounts::Slot> Slot =
            getCountedSlot(O, Summary.Definition))
      For[*O.Param][*Slot] = 1;
  for (auto &[Param, Row] : For)
    Row.capPerSlot();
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
    if (!D.Name.empty())
      Obj["name"] = D.Name;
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

/// Reads the unsigned integer at \p Key into \p Out, if there is one.
static llvm::Error readOptionalUnsigned(const Object &Obj, llvm::StringRef Key,
                                        std::optional<unsigned> &Out) {
  if (!Obj.get(Key))
    return llvm::Error::success();
  llvm::Expected<unsigned> Value = readUnsigned(Obj, Key);
  if (!Value)
    return Value.takeError();
  Out = *Value;
  return llvm::Error::success();
}

/// Reads the expansion key of \p Obj into \p Out, if it has one.
static llvm::Error readExpansion(const Object &Obj, uint64_t &Out) {
  const llvm::json::Value *V = Obj.get(keys::Expansion);
  if (!V)
    return llvm::Error::success();
  std::optional<llvm::StringRef> Hex = V->getAsString();
  if (!Hex || Hex->size() != 16 || Hex->getAsInteger(16, Out) || !Out)
    return makeSawButExpectedError(
        *V, "16 hexadecimal digits, not all zero, at key 'e'");
  return llvm::Error::success();
}

/// Reads the index of a file at key "file" of \p Obj into \p Out, 0 if there
/// is none, which must be less than \p NumFiles.
static llvm::Error readFile(const Object &Obj, size_t NumFiles, unsigned &Out) {
  std::optional<unsigned> File;
  if (llvm::Error Err = readOptionalUnsigned(Obj, keys::File, File))
    return Err;
  Out = File.value_or(0);
  if (Out >= NumFiles)
    return File
               ? makeSawButExpectedError(*Obj.get(keys::File),
                                         "a file index less than %zu", NumFiles)
               : makeSawButExpectedError(
                     Obj, "a location in a summary whose 'fs' is not "
                          "empty (no key 'fi' is file 0)");
  return llvm::Error::success();
}

/// Reads the location of a declaration from the keys "file", "line",
/// "column" and "expansion" of \p Obj.
static llvm::Expected<DeclarationLocation> readLocation(const Object &Obj,
                                                        size_t NumFiles) {
  DeclarationLocation L;
  for (auto [Field, Key] :
       {std::pair{&L.Line, keys::Line}, std::pair{&L.Column, keys::Column}}) {
    llvm::Expected<unsigned> Value = readUnsigned(Obj, Key);
    if (!Value)
      return Value.takeError();
    *Field = *Value;
  }
  if (llvm::Error Err = readFile(Obj, NumFiles, L.File))
    return std::move(Err);
  if (llvm::Error Err = readExpansion(Obj, L.Expansion))
    return std::move(Err);
  return L;
}

/// Reads the locations of copies in other files at key "elsewhere" of
/// \p Obj, if it has one, into \p Out: one per file, sorted by file, none in
/// the file \p File of the location they are candidates with.
static llvm::Error readElsewhere(const Object &Obj, size_t NumFiles,
                                 unsigned File,
                                 std::vector<DeclarationLocation> &Out) {
  const llvm::json::Value *V = Obj.get("elsewhere");
  if (!V)
    return llvm::Error::success();
  const Array *List = V->getAsArray();
  if (!List || List->empty())
    return makeSawButExpectedError(*V, "a non-empty array at key 'elsewhere'");
  for (const llvm::json::Value &Item : *List) {
    const Object *AtObj = Item.getAsObject();
    if (!AtObj)
      return makeSawButExpectedError(Item, "a location");
    llvm::Expected<DeclarationLocation> At = readLocation(*AtObj, NumFiles);
    if (!At)
      return At.takeError();
    if (At->File == File || (!Out.empty() && Out.back().File >= At->File))
      return makeSawButExpectedError(
          Item, "locations in other files than the first, one per file, "
                "sorted by file");
    Out.push_back(*At);
  }
  return llvm::Error::success();
}

/// Reads the annotation \p V (CheckedAnnotation).
static llvm::Expected<CheckedAnnotation>
readAnnotation(const llvm::json::Value &V) {
  const Object *Obj = V.getAsObject();
  if (!Obj)
    return makeSawButExpectedError(V, "an annotation object");
  CheckedAnnotation A;
  std::optional<AnnotationKind> Kind;
  if (std::optional<llvm::StringRef> K = Obj->getString("kind"))
    Kind = annotationKindFromString(*K);
  if (!Kind)
    return makeSawButExpectedError(V, "an annotation 'kind'");
  A.Kind = *Kind;
  llvm::Expected<unsigned> Param = readUnsigned(*Obj, keys::Param);
  if (!Param)
    return Param.takeError();
  A.Param = *Param;
  if (const llvm::json::Value *Trusted = Obj->get("trusted")) {
    if (Trusted->getAsBoolean() != false)
      return makeSawButExpectedError(*Trusted, "false at key 'trusted'");
    A.Trusted = false;
  }
  if (const llvm::json::Value *Reason = Obj->get("reason")) {
    std::optional<llvm::StringRef> R = Reason->getAsString();
    if (!R || R->empty())
      return makeSawButExpectedError(*Reason,
                                     "a non-empty string at key 'reason'");
    A.Reason = R->str();
  }
  if (const llvm::json::Value *Name = Obj->get("param_name")) {
    std::optional<llvm::StringRef> N = Name->getAsString();
    if (!N || N->empty())
      return makeSawButExpectedError(*Name,
                                     "a non-empty string at key 'param_name'");
    A.ParamName = N->str();
  }
  return A;
}

/// Reads the mechanism at \p Key into \p Out, if there is one. It must be one
/// of \p Allowed.
static llvm::Error readMechanism(const Object &Obj, llvm::StringRef Key,
                                 std::initializer_list<Mechanism> Allowed,
                                 Mechanism &Out) {
  const llvm::json::Value *V = Obj.get(Key);
  if (!V)
    return llvm::Error::success();
  std::optional<llvm::StringRef> Name = V->getAsString();
  std::optional<Mechanism> M = Name ? mechanismFromString(*Name) : std::nullopt;
  if (!M || !llvm::is_contained(Allowed, *M))
    return makeSawButExpectedError(*V, "a mechanism at key '%s'",
                                   Key.str().c_str());
  Out = *M;
  return llvm::Error::success();
}

/// Reads what conditional mechanisms decide from the key "if" of \p Obj, if
/// it has one. \p Decided is whether the verdict is decided unconditionally,
/// which excludes it.
static llvm::Error readConditional(const Object &Obj, bool Decided,
                                   llvm::StringRef DecidedKey,
                                   std::vector<ConditionalVerdict> &Out) {
  const llvm::json::Value *If = Obj.get("if");
  if (!If)
    return llvm::Error::success();
  const Object *Verdicts = If->getAsObject();
  if (!Verdicts)
    return makeSawButExpectedError(*If, "an object at key 'if'");
  if (Decided)
    return makeSawButExpectedError(*If, "no key 'if' with a key '%s'",
                                   DecidedKey.str().c_str());
  for (const auto &[Name, Value] : *Verdicts) {
    std::optional<Mechanism> M = mechanismFromString(Name);
    if (!M || !isConditional(*M))
      return makeSawButExpectedError(*If, "a conditional mechanism, not '%s'",
                                     Name.str().c_str());
    std::optional<llvm::StringRef> Verdict = Value.getAsString();
    if (Verdict != toString(getVerdict(*M)))
      return makeSawButExpectedError(Value, "'%s'",
                                     toString(getVerdict(*M)).str().c_str());
    addConditionalVerdict(Out, *M);
  }
  return llvm::Error::success();
}

/// \returns the parameter \p V written by serializeParam, if it is one.
static std::optional<unsigned> readParam(const llvm::json::Value &V) {
  if (V.getAsString() == "this")
    return ImplicitObjectParam;
  std::optional<int64_t> Int = V.getAsInteger();
  if (!Int || *Int < 0 || *Int >= ImplicitObjectParam)
    return std::nullopt;
  return static_cast<unsigned>(*Int);
}

/// Reads the parameter at \p Key of \p Obj into \p Out, if there is one.
static llvm::Error readOptionalParam(const Object &Obj, llvm::StringRef Key,
                                     std::optional<unsigned> &Out) {
  const llvm::json::Value *V = Obj.get(Key);
  if (!V)
    return llvm::Error::success();
  Out = readParam(*V);
  if (!Out)
    return makeSawButExpectedError(
        *V, "a parameter index or \"this\" at key '%s'", Key.str().c_str());
  return llvm::Error::success();
}

/// Reads what an obligation (or body charge) of \p Category decided by \p By
/// trusts, at key "trusts" of \p Obj, into
/// \p Out: what trusting an annotation decides (trustsAnnotation) names what
/// it trusts, and only that: an owner class, Null, Lifetime and Escape
/// obligations (an Escape one names none for a standard smart pointer);
/// an unchecked annotation, Null, Escape and Lifetime (`NODELETE`) ones; an
/// entry of the extraction configuration, Null ones (a class) and Escape
/// ones (an allocator, Configured only).
static llvm::Error readTrusts(const Object &Obj, ObligationCategory Category,
                              Mechanism By,
                              JSONFormat::EntityIdFromJSONFn FromJSON,
                              std::optional<EntityId> &Out) {
  if (const llvm::json::Value *Trusts = Obj.get("trusts")) {
    const Object *IdObj = Trusts->getAsObject();
    if (!IdObj || !trustsAnnotation(By))
      return makeSawButExpectedError(
          *Trusts,
          "an entity id at key 'trusts', with 'by' being '%s', '%s', '%s' or "
          "'%s'",
          toString(Mechanism::OwnerInvariant).str().c_str(),
          toString(Mechanism::UncheckedAnnotation).str().c_str(),
          toString(Mechanism::Configured).str().c_str(),
          toString(Mechanism::ConfiguredTrap).str().c_str());
    llvm::Expected<EntityId> Id = FromJSON(*IdObj);
    if (!Id)
      return Id.takeError();
    Out = *Id;
  }
  if (!trustsAnnotation(By))
    return llvm::Error::success();
  bool Unchecked = By == Mechanism::UncheckedAnnotation;
  bool Configured =
      By == Mechanism::Configured || By == Mechanism::ConfiguredTrap;
  bool OwnedEscape =
      By == Mechanism::OwnerInvariant && Category == ObligationCategory::Escape;
  bool Allowed = Category == ObligationCategory::Null ||
                 (!Configured && Category == ObligationCategory::Lifetime) ||
                 ((Unchecked || By == Mechanism::Configured) &&
                  Category == ObligationCategory::Escape) ||
                 OwnedEscape;
  if ((!Out && !OwnedEscape) || !Allowed)
    return makeSawButExpectedError(
        Obj, "a %s obligation with a key 'trusts', with 'by' being '%s'",
        By == Mechanism::Configured       ? "null or escape"
        : By == Mechanism::ConfiguredTrap ? "null"
                                          : "null, lifetime or escape",
        toString(By).str().c_str());
  return llvm::Error::success();
}

/// \returns the obligation category named by the string \p V, if it is one.
static std::optional<ObligationCategory>
readCategory(const llvm::json::Value &V) {
  std::optional<llvm::StringRef> Name = V.getAsString();
  return Name ? categoryFromString(*Name) : std::nullopt;
}

/// Reads the reported use of \p Obj, a charge in a body or an obligation of
/// category \p Category, if it has one: only Lifetime obligations do.
static llvm::Error readReported(const Object &Obj, ObligationCategory Category,
                                ReportedUse &Out) {
  const llvm::json::Value *V = Obj.get(keys::Reported);
  if (!V)
    return llvm::Error::success();
  std::optional<llvm::StringRef> Name = V->getAsString();
  std::optional<ReportedUse> R =
      Name ? reportedUseFromString(*Name) : std::nullopt;
  if (!R || Category != ObligationCategory::Lifetime)
    return makeSawButExpectedError(
        *V, "'dangling' or 'invalidated' at key 'rp' of a lifetime obligation");
  Out = *R;
  return llvm::Error::success();
}

/// Reads the obligation \p Obj.
static llvm::Expected<Obligation>
readObligation(const Object *Obj, size_t NumFiles,
               JSONFormat::EntityIdFromJSONFn FromJSON) {
  const llvm::json::Value *CategoryValue = Obj->get(keys::Category);
  if (!CategoryValue)
    return makeSawButExpectedError(*Obj, "an object with a key 'k'");
  std::optional<ObligationCategory> Category = readCategory(*CategoryValue);
  if (!Category)
    return makeSawButExpectedError(*CategoryValue, "an obligation category");
  Obligation O{*Category, 0, 0, 0};
  for (auto [Field, Key] :
       {std::pair{&O.Line, keys::Line}, std::pair{&O.Column, keys::Column}}) {
    llvm::Expected<unsigned> Value = readUnsigned(*Obj, Key);
    if (!Value)
      return Value.takeError();
    *Field = *Value;
  }
  if (llvm::Error Err = readFile(*Obj, NumFiles, O.File))
    return std::move(Err);
  if (Obj->get(keys::Ordinal)) {
    llvm::Expected<unsigned> Ordinal = readUnsigned(*Obj, keys::Ordinal);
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
  } else if (Obj->get(keys::Param)) {
    O.By = Mechanism::Exported;
  }
  if (llvm::Error Err = readOptionalParam(*Obj, keys::Param, O.Param))
    return std::move(Err);
  if (O.Param && O.By != Mechanism::Exported)
    return makeSawButExpectedError(*Obj->get(keys::Param),
                                   "no key 'p' unless 'by' is '%s'",
                                   toString(Mechanism::Exported).str().c_str());
  if (const llvm::json::Value *Export = Obj->get(keys::Export)) {
    std::optional<llvm::StringRef> Name = Export->getAsString();
    std::optional<ExportKind> K =
        Name ? exportKindFromString(*Name) : std::nullopt;
    if (!K || O.By != Mechanism::Exported)
      return makeSawButExpectedError(
          *Export, "an export kind, with 'by' being '%s'",
          toString(Mechanism::Exported).str().c_str());
    O.Export = *K;
  }
  // An export is about a parameter; an into export is about the object.
  if (O.By == Mechanism::Exported &&
      (!O.Param || (O.Export == ExportKind::Into &&
                    (O.Param != ImplicitObjectParam ||
                     O.Category != ObligationCategory::Escape))))
    return makeSawButExpectedError(
        *Obj, "an export with a parameter, or an escape into export with "
              "the implicit object parameter");
  // What the function can check itself is charged in its body.
  if (O.By == Mechanism::Exported && !isCallerOnly(O.Category))
    return makeSawButExpectedError(
        *Obj,
        "an exported obligation of a category only the caller can "
        "guarantee, not '%s'",
        toString(O.Category).str().c_str());
  if (llvm::Error Err =
          readConditional(*Obj, O.By != Mechanism::None, "by", O.Conditional))
    return std::move(Err);
  if (llvm::Error Err = readExpansion(*Obj, O.Expansion))
    return std::move(Err);
  if (llvm::Error Err = readTrusts(*Obj, O.Category, O.By, FromJSON, O.Trusts))
    return std::move(Err);
  if (llvm::Error Err = readReported(*Obj, O.Category, O.Reported))
    return std::move(Err);
  return O;
}

/// Reads the obligations of the array \p V (see serializeObligations) into
/// \p Out, sorted by key.
static llvm::Error readObligations(const llvm::json::Value &V, size_t NumFiles,
                                   JSONFormat::EntityIdFromJSONFn FromJSON,
                                   std::vector<Obligation> &Out) {
  const Array *List = V.getAsArray();
  if (!List)
    return makeSawButExpectedError(V, "an array of obligations");
  for (const llvm::json::Value &Value : *List) {
    const Object *Obj = Value.getAsObject();
    if (!Obj)
      return makeSawButExpectedError(Value, "an object");
    llvm::Expected<Obligation> O = readObligation(Obj, NumFiles, FromJSON);
    if (!O)
      return O.takeError();
    Out.push_back(std::move(*O));
  }
  llvm::stable_sort(Out, [](const Obligation &L, const Obligation &R) {
    return std::tie(L.File, L.Line, L.Column, L.Expansion, L.Ordinal,
                    L.Category) < std::tie(R.File, R.Line, R.Column,
                                           R.Expansion, R.Ordinal, R.Category);
  });
  return llvm::Error::success();
}

/// Reads the argument \p V: that at \p Position of "args", whose parameter
/// is \p Position unless "param" (another explicit parameter) says, or, if
/// \p Position is ImplicitObjectParam, that at "this", without "param".
/// Reads what the argument \p A knows of what it passes: the mechanisms
/// at keys "lt" (with "lo" the owner class trusted for "owner-invariant"),
/// "es" (one of \p Escapes), "oq" and "in", and what conditional mechanisms
/// decide ("if"), also with a "lt" of lifetime safety if
/// \p IfWithLifetimeSafety.
static llvm::Error readKnowledge(const Object &Obj,
                                 std::initializer_list<Mechanism> Escapes,
                                 bool IfWithLifetimeSafety,
                                 JSONFormat::EntityIdFromJSONFn FromJSON,
                                 CallArgument &A) {
  if (llvm::Error Err =
          readMechanism(Obj, keys::Lifetime,
                        {Mechanism::LifetimeSafety, Mechanism::StaticStorage,
                         Mechanism::WebKitBorrow, Mechanism::ObjCArc,
                         Mechanism::GcManaged, Mechanism::OwnerInvariant},
                        A.Lifetime))
    return Err;
  if (const llvm::json::Value *Owner = Obj.get(keys::LifetimeOwner)) {
    const Object *IdObj = Owner->getAsObject();
    if (!IdObj || A.Lifetime != Mechanism::OwnerInvariant)
      return makeSawButExpectedError(
          *Owner, "an entity id at key 'lo', with 'lt' being '%s'",
          toString(Mechanism::OwnerInvariant).str().c_str());
    llvm::Expected<EntityId> Id = FromJSON(*IdObj);
    if (!Id)
      return Id.takeError();
    A.Owner = *Id;
  } else if (A.Lifetime == Mechanism::OwnerInvariant) {
    return makeSawButExpectedError(
        Obj, "a key 'lo', with 'lt' being '%s'",
        toString(Mechanism::OwnerInvariant).str().c_str());
  }
  if (llvm::Error Err =
          readConditional(Obj,
                          A.Lifetime != Mechanism::None &&
                              !(IfWithLifetimeSafety &&
                                A.Lifetime == Mechanism::LifetimeSafety),
                          keys::Lifetime, A.Conditional))
    return Err;
  if (llvm::Error Err = readMechanism(Obj, keys::Escape, Escapes, A.Escape))
    return Err;
  if (llvm::Error Err = readMechanism(Obj, keys::OpaqueBy,
                                      {Mechanism::StaticStorage}, A.Opaque))
    return Err;
  return readMechanism(Obj, keys::Into, {Mechanism::OwnStorage}, A.Into);
}

static llvm::Expected<CallArgument>
readArgument(const llvm::json::Value &V, unsigned Position,
             JSONFormat::EntityIdFromJSONFn FromJSON) {
  CallArgument A{Position};
  // The code of an argument (compactArgument).
  if (!V.getAsObject()) {
    if (V.getAsString() == OwnStorageCode)
      A.Into = Mechanism::OwnStorage;
    else if (!(A.Forwards = readParam(V)))
      return makeSawButExpectedError(
          V, "an object, a parameter index, \"this\" or \"%s\"",
          OwnStorageCode.data());
    return A;
  }
  const Object *Obj = V.getAsObject();
  if (const llvm::json::Value *Param = Obj->get(keys::Param)) {
    std::optional<int64_t> Int = Param->getAsInteger();
    if (Position == ImplicitObjectParam || !Int || *Int < 0 ||
        *Int >= ImplicitObjectParam || *Int == Position)
      return makeSawButExpectedError(
          *Param, "a parameter index other than the position of the argument "
                  "at key 'p', in an argument at key 'a'");
    A.Param = static_cast<unsigned>(*Int);
  }
  // What lifetime safety credits only decides for a callee it vouches for:
  // what conditional mechanisms decide is kept with it.
  if (llvm::Error Err =
          readKnowledge(*Obj, {Mechanism::StaticStorage},
                        /*IfWithLifetimeSafety=*/true, FromJSON, A))
    return std::move(Err);
  if (llvm::Error Err = readOptionalParam(*Obj, keys::Forwards, A.Forwards))
    return std::move(Err);
  if (const llvm::json::Value *Opaque = Obj->get(keys::Opaque)) {
    if (Opaque->getAsBoolean() != true || !A.Forwards)
      return makeSawButExpectedError(*Opaque,
                                     "true at key 'op', with a key 'fw'");
    A.ForwardsOpaque = true;
  }
  if (const llvm::json::Value *Local = Obj->get(keys::ForwardsLocal)) {
    if (Local->getAsBoolean() != true || !A.Forwards)
      return makeSawButExpectedError(*Local,
                                     "true at key 'lc', with a key 'fw'");
    A.ForwardsLocal = true;
  }
  if (const llvm::json::Value *View = Obj->get(keys::ForwardsView)) {
    if (View->getAsBoolean() != true || !A.Forwards)
      return makeSawButExpectedError(*View,
                                     "true at key 'vw', with a key 'fw'");
    A.ForwardsView = true;
  }
  if (const llvm::json::Value *Also = Obj->get(keys::ForwardsAlso)) {
    const Array *Params = Also->getAsArray();
    if (!Params || Params->empty() || !A.ForwardsOpaque)
      return makeSawButExpectedError(
          *Also, "a non-empty array at key 'fa', with a key 'op'");
    for (const llvm::json::Value &V : *Params) {
      std::optional<unsigned> P = readParam(V);
      if (!P ||
          *P <= (A.ForwardsAlso.empty() ? *A.Forwards : A.ForwardsAlso.back()))
        return makeSawButExpectedError(
            V, "parameters after the one at key 'fw', sorted and unique");
      A.ForwardsAlso.push_back(*P);
    }
  }
  if (const llvm::json::Value *Unknown = Obj->get(keys::Unknown)) {
    std::optional<llvm::StringRef> Name = Unknown->getAsString();
    A.IfUnknown = Name ? unknownArgumentFromString(*Name) : std::nullopt;
    if (!A.IfUnknown)
      return makeSawButExpectedError(*Unknown,
                                     "'pointer' or 'reference' at key 'u'");
  }
  if (const llvm::json::Value *NoEscape = Obj->get(keys::NoEscape)) {
    const Object *IdObj = NoEscape->getAsObject();
    if (!IdObj || !A.IfUnknown)
      return makeSawButExpectedError(
          *NoEscape, "an entity id at key 'ne', with a key 'u'");
    llvm::Expected<EntityId> Id = FromJSON(*IdObj);
    if (!Id)
      return Id.takeError();
    A.NoEscape = *Id;
  }
  // The writer writes these as their codes, as it does not write a param
  // that is the position.
  if (Obj->size() == 1 && (A.Forwards || A.Into != Mechanism::None))
    return makeSawButExpectedError(
        V, "the code of an argument that only has a key 'fw' or 'in'");
  // A call records only the arguments it knows something about.
  if (A.Lifetime == Mechanism::None && A.Conditional.empty() &&
      A.Escape == Mechanism::None && A.Opaque == Mechanism::None &&
      A.Into == Mechanism::None && !A.Forwards && !A.IfUnknown)
    return makeSawButExpectedError(
        V, "an argument with a key 'lt', 'if', 'es', 'oq', 'in', "
           "'fw' or 'u'");
  return A;
}

static llvm::Expected<CallSite>
readCall(const llvm::json::Value &V, const UnsafetyScoreEntitySummary &Summary,
         JSONFormat::EntityIdFromJSONFn FromJSON) {
  const Object *Obj = V.getAsObject();
  if (!Obj)
    return makeSawButExpectedError(V, "an object");

  CallKind Kind = CallKind::Direct;
  if (const llvm::json::Value *KindValue = Obj->get("kind")) {
    std::optional<llvm::StringRef> KindName = KindValue->getAsString();
    std::optional<CallKind> K =
        KindName ? callKindFromString(*KindName) : std::nullopt;
    if (!K)
      return makeSawButExpectedError(*KindValue, "a call kind");
    Kind = *K;
  }

  CallSite C{Kind, std::nullopt, 0, 0, 0};
  for (auto [Field, Key] :
       {std::pair{&C.Line, keys::Line}, std::pair{&C.Column, keys::Column}}) {
    llvm::Expected<unsigned> Value = readUnsigned(*Obj, Key);
    if (!Value)
      return Value.takeError();
    *Field = *Value;
  }
  if (llvm::Error Err = readFile(*Obj, Summary.Files.size(), C.File))
    return std::move(Err);
  std::optional<unsigned> Ordinal;
  if (llvm::Error Err = readOptionalUnsigned(*Obj, keys::Ordinal, Ordinal))
    return std::move(Err);
  C.Ordinal = Ordinal.value_or(0);
  if (llvm::Error Err = readExpansion(*Obj, C.Expansion))
    return std::move(Err);

  const llvm::json::Value *Callee = Obj->get(keys::Callee);
  if (Callee) {
    if (Kind == CallKind::Indirect || Kind == CallKind::Message)
      return makeSawButExpectedError(
          *Callee, "no key 'f' in an indirect call or message");
    const Object *CalleeObj = Callee->getAsObject();
    if (!CalleeObj)
      return makeSawButExpectedError(*Callee, "an entity id at key 'f'");
    llvm::Expected<EntityId> Id = FromJSON(*CalleeObj);
    if (!Id)
      return Id.takeError();
    C.Callee = *Id;
  } else if (Kind != CallKind::Indirect && Kind != CallKind::Message) {
    return makeSawButExpectedError(*Obj, "an object with a key 'f'");
  }

  if (const llvm::json::Value *ArgsValue = Obj->get(keys::Args)) {
    const Array *Args = ArgsValue->getAsArray();
    if (!Args)
      return makeSawButExpectedError(*ArgsValue, "an array at key 'a'");
    for (const llvm::json::Value &ArgValue : *Args) {
      llvm::Expected<CallArgument> A =
          readArgument(ArgValue, &ArgValue - Args->data(), FromJSON);
      if (!A)
        return A.takeError();
      if (!C.Arguments.empty() && C.Arguments.back().Param >= A->Param)
        return makeSawButExpectedError(ArgValue,
                                       "an argument for a parameter after %u",
                                       C.Arguments.back().Param);
      C.Arguments.push_back(std::move(*A));
    }
  }
  if (const llvm::json::Value *This = Obj->get(keys::This)) {
    llvm::Expected<CallArgument> A =
        readArgument(*This, ImplicitObjectParam, FromJSON);
    if (!A)
      return A.takeError();
    C.Arguments.push_back(std::move(*A));
  }

  return C;
}

static llvm::Expected<std::unique_ptr<EntitySummary>>
deserialize(const Object &Data, EntityIdTable &,
            JSONFormat::EntityIdFromJSONFn FromJSON) {
  auto Summary = std::make_unique<UnsafetyScoreEntitySummary>();

  if (const llvm::json::Value *PathValue = Data.get("path")) {
    std::optional<llvm::StringRef> Path = PathValue->getAsString();
    if (!Path || Path->empty() || Data.size() != 1)
      return makeSawButExpectedError(
          Data, "a file summary with nothing but a non-empty string at key "
                "'path'");
    Summary->FilePath = Path->str();
    return std::move(Summary);
  }

  // The only file of a function is written as the file of its definition,
  // an entity id rather than an index.
  const Object *DefObj = Data.getObject(keys::Definition);
  const Object *DefFile = DefObj ? DefObj->getObject(keys::File) : nullptr;
  const llvm::json::Value *FilesValue = Data.get(keys::Files);
  const Array *Files = FilesValue ? FilesValue->getAsArray() : nullptr;
  if (FilesValue && !Files)
    return makeSawButExpectedError(*FilesValue, "an array at key 'fs'");
  if (Files && DefFile)
    return makeSawButExpectedError(
        *DefObj->get(keys::File),
        "a file index at key 'fi' of the definition, with a key 'fs'");
  // The writer folds it into the definition.
  if (Files && Files->size() == 1 && DefObj)
    return makeSawButExpectedError(
        *FilesValue, "the only file of a function at key 'fi' of the "
                     "definition, not at key 'fs'");
  const Array NoFiles;
  if (DefFile) {
    llvm::Expected<EntityId> Id = FromJSON(*DefFile);
    if (!Id)
      return Id.takeError();
    Summary->Files.push_back(*Id);
  }
  for (const llvm::json::Value &F : Files ? *Files : NoFiles) {
    const Object *IdObj = F.getAsObject();
    if (!IdObj)
      return makeSawButExpectedError(F, "the entity id of a file");
    llvm::Expected<EntityId> Id = FromJSON(*IdObj);
    if (!Id)
      return Id.takeError();
    Summary->Files.push_back(*Id);
  }
  std::vector<EntityId> SortedFiles = Summary->Files;
  llvm::sort(SortedFiles);
  if (llvm::adjacent_find(SortedFiles) != SortedFiles.end())
    return makeSawButExpectedError(*Data.get(keys::Files),
                                   "the entity ids of files, unique");

  if (const llvm::json::Value *Obligations = Data.get(keys::Obligations)) {
    if (!Obligations->getAsArray())
      return makeSawButExpectedError(*Obligations, "an array at key 'o'");
    if (llvm::Error Err = readObligations(*Obligations, Summary->Files.size(),
                                          FromJSON, Summary->Obligations))
      return std::move(Err);
  }

  if (const llvm::json::Value *CountsValue = Data.get(keys::ExportCounts)) {
    const Array *Rows = CountsValue->getAsArray();
    if (!Rows)
      return makeSawButExpectedError(*CountsValue, "an array at key 'ec'");
    for (const llvm::json::Value &V : *Rows) {
      const Object *Obj = V.getAsObject();
      if (!Obj || !Obj->get(keys::Param))
        return makeSawButExpectedError(V,
                                       "a row of export counts with a key 'p'");
      llvm::Expected<ExportCounts> Row = readCounts(V, {keys::Param});
      if (!Row)
        return Row.takeError();
      if (Row->empty())
        return makeSawButExpectedError(V,
                                       "a row of export counts with a count");
      std::optional<unsigned> Param;
      if (llvm::Error Err = readOptionalParam(*Obj, keys::Param, Param))
        return std::move(Err);
      if (!Summary->ExportedFor.try_emplace(*Param, *Row).second)
        return makeSawButExpectedError(
            V, "rows of export counts for different parameters");
    }
  }

  if (const llvm::json::Value *CallsValue = Data.get(keys::Calls)) {
    const Array *Calls = CallsValue->getAsArray();
    if (!Calls)
      return makeSawButExpectedError(*CallsValue, "an array at key 'x'");
    for (const llvm::json::Value &V : *Calls) {
      llvm::Expected<CallSite> C = readCall(V, *Summary, FromJSON);
      if (!C)
        return C.takeError();
      Summary->Calls.push_back(std::move(*C));
    }
  }

  if (const llvm::json::Value *TakenValue = Data.get("address_taken")) {
    const Array *Taken = TakenValue->getAsArray();
    if (!Taken)
      return makeSawButExpectedError(*TakenValue,
                                     "an array at key 'address_taken'");
    for (const llvm::json::Value &V : *Taken) {
      const Object *Obj = V.getAsObject();
      if (!Obj)
        return makeSawButExpectedError(V, "an entity id");
      llvm::Expected<EntityId> Id = FromJSON(*Obj);
      if (!Id)
        return Id.takeError();
      Summary->AddressTaken.push_back(*Id);
    }
    llvm::sort(Summary->AddressTaken);
    Summary->AddressTaken.erase(llvm::unique(Summary->AddressTaken),
                                Summary->AddressTaken.end());
  }

  if (const llvm::json::Value *OwnerValue = Data.get("owner_invariant")) {
    const Object *Obj = OwnerValue->getAsObject();
    if (!Obj)
      return makeSawButExpectedError(*OwnerValue,
                                     "an object at key 'owner_invariant'");
    llvm::Expected<DeclarationLocation> D =
        readLocation(*Obj, Summary->Files.size());
    if (!D)
      return D.takeError();
    Summary->OwnerInvariant = *D;
    if (llvm::Error Err = readElsewhere(*Obj, Summary->Files.size(), D->File,
                                        Summary->OwnerInvariantElsewhere))
      return std::move(Err);
  }

  if (const llvm::json::Value *TrustedValue =
          Data.get("trusted_declarations")) {
    const Array *Trusted = TrustedValue->getAsArray();
    if (!Trusted)
      return makeSawButExpectedError(*TrustedValue,
                                     "an array at key 'trusted_declarations'");
    for (const llvm::json::Value &V : *Trusted) {
      const Object *Obj = V.getAsObject();
      const Object *DeclObj = Obj ? Obj->getObject("decl") : nullptr;
      if (!DeclObj)
        return makeSawButExpectedError(
            V, "an object with an entity id at key 'decl'");
      std::optional<llvm::StringRef> Name = "";
      if (const llvm::json::Value *NameValue = Obj->get("name")) {
        Name = NameValue->getAsString();
        if (!Name || Name->empty())
          return makeSawButExpectedError(*NameValue,
                                         "a non-empty string at key 'name'");
      }
      llvm::Expected<EntityId> Id = FromJSON(*DeclObj);
      if (!Id)
        return Id.takeError();
      llvm::Expected<DeclarationLocation> At =
          readLocation(*Obj, Summary->Files.size());
      if (!At)
        return At.takeError();
      TrustedDeclaration D{*Id, Name->str(), false, *At};
      for (auto [Key, Field] : {std::pair{"internal", &D.Internal},
                                std::pair{"holder", &D.Holder}}) {
        const llvm::json::Value *Flag = Obj->get(Key);
        if (!Flag)
          continue;
        std::optional<bool> B = Flag->getAsBoolean();
        if (!B)
          return makeSawButExpectedError(*Flag, "a boolean at key '%s'", Key);
        *Field = *B;
      }
      Summary->TrustedDeclarations.push_back(std::move(D));
    }
    // Written in any order (linking rewrites the entity ids in place); kept
    // sorted and unique, as extracted.
    llvm::sort(Summary->TrustedDeclarations);
    Summary->TrustedDeclarations.erase(
        llvm::unique(Summary->TrustedDeclarations),
        Summary->TrustedDeclarations.end());
  }

  if (const llvm::json::Value *DefValue = Data.get(keys::Definition)) {
    const Object *Def = DefValue->getAsObject();
    if (!Def)
      return makeSawButExpectedError(*DefValue, "an object at key 'd'");
    FunctionDefinition D;
    for (auto [Field, Key] :
         {std::pair{&D.Line, keys::Line}, std::pair{&D.Column, keys::Column}}) {
      llvm::Expected<unsigned> Value = readUnsigned(*Def, Key);
      if (!Value)
        return Value.takeError();
      *Field = *Value;
    }
    if (!DefFile)
      if (llvm::Error Err = readFile(*Def, Summary->Files.size(), D.File))
        return std::move(Err);
    if (llvm::Error Err = readExpansion(*Def, D.Expansion))
      return std::move(Err);
    D.Vis = FunctionVisibility::Discardable;
    if (const llvm::json::Value *VisValue = Def->get("visibility")) {
      std::optional<llvm::StringRef> Vis = VisValue->getAsString();
      std::optional<FunctionVisibility> V =
          Vis ? visibilityFromString(*Vis) : std::nullopt;
      if (!V)
        return makeSawButExpectedError(*Def,
                                       "a visibility at key 'visibility'");
      D.Vis = *V;
    }
    if (const llvm::json::Value *Virtual = Def->get("virtual")) {
      std::optional<bool> B = Virtual->getAsBoolean();
      if (!B)
        return makeSawButExpectedError(*Virtual, "a boolean at key 'virtual'");
      D.Virtual = *B;
    }
    if (const llvm::json::Value *Vouched = Def->get(keys::LifetimeVouched)) {
      std::optional<bool> B = Vouched->getAsBoolean();
      if (!B)
        return makeSawButExpectedError(*Vouched, "a boolean at key 'lv'");
      D.LifetimeVouched = *B;
    }
    if (const llvm::json::Value *NonNull = Def->get("nonnull_return")) {
      std::optional<bool> B = NonNull->getAsBoolean();
      if (!B)
        return makeSawButExpectedError(*NonNull,
                                       "a boolean at key 'nonnull_return'");
      D.NonNullReturn = *B;
    }
    if (const llvm::json::Value *AnnotationsValue = Def->get("annotations")) {
      const Array *Annotations = AnnotationsValue->getAsArray();
      if (!Annotations)
        return makeSawButExpectedError(*AnnotationsValue,
                                       "an array at key 'annotations'");
      for (const llvm::json::Value &V : *Annotations) {
        llvm::Expected<CheckedAnnotation> A = readAnnotation(V);
        if (!A)
          return A.takeError();
        if (!D.Annotations.empty() && D.Annotations.back().key() >= A->key())
          return makeSawButExpectedError(
              V, "annotations sorted by kind and parameter, and unique");
        D.Annotations.push_back(*A);
      }
    }
    if (llvm::Error Err =
            readElsewhere(*Def, Summary->Files.size(), D.File, D.Elsewhere))
      return std::move(Err);
    Summary->Definition = D;
  }

  if (const llvm::json::Value *Internal = Data.get("internal")) {
    std::optional<bool> B = Internal->getAsBoolean();
    if (!B)
      return makeSawButExpectedError(*Internal, "a boolean at key 'internal'");
    Summary->Internal = *B;
  }
  if (const llvm::json::Value *TU = Data.get("translation_unit")) {
    const Object *Obj = TU->getAsObject();
    const llvm::json::Value *Roots = Obj ? Obj->get("system_roots") : nullptr;
    if (!Roots)
      return makeSawButExpectedError(
          *TU, "an object with 'system_roots' at key 'translation_unit'");
    if (!Summary->empty() || Summary->Definition || !Summary->Files.empty())
      return makeSawButExpectedError(
          *TU, "a summary with nothing but 'translation_unit'");
    Summary->TranslationUnit.emplace();
    if (llvm::Error Err =
            readRoots(*Roots, Summary->TranslationUnit->SystemRoots))
      return std::move(Err);
    TranslationUnitFacts &Facts = *Summary->TranslationUnit;
    for (const auto &[Key, Value] : *Obj) {
      if (Key == "system_roots")
        continue;
      if (Key == "config") {
        std::optional<llvm::StringRef> FP = Value.getAsString();
        if (!FP || FP->empty())
          return makeSawButExpectedError(Value,
                                         "a non-empty string at key 'config'");
        Facts.ExtractionConfig = FP->str();
        continue;
      }
      if ((Key != "wrapv" && Key != "no_strict_aliasing") ||
          Value.getAsBoolean() != true)
        return makeSawButExpectedError(
            Value, "only 'system_roots', 'wrapv': true, 'no_strict_aliasing': "
                   "true and 'config' in 'translation_unit'");
      (Key == "wrapv" ? Facts.SignedOverflowDefined : Facts.RelaxedAliasing) =
          true;
    }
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

//===----------------------------------------------------------------------===//
// Whole-program result
//===----------------------------------------------------------------------===//
//
// UnsafetyScoreResult:
//
//   {"files": ["/path/a.cpp"],
//    "counts": [{"lifetime": 2, "lifetime-opaque": 1}],
//    "owners": [[<entity id>], [<entity id>, <entity id>]],
//    "entities": [{"id": <entity id>, "fi": 0, "internal": true},
//                 {"id": <entity id>, "name": "ext"}],
//    "charges": [
//      {"k": "null", "fi": 0, "l": 3, "c": 5, "by": "known-non-null",
//       "owners": 0},
//      {"origin": "call", "fi": 0, "l": 4, "c": 3, "n": 1,
//       "f": <entity id>, "p": 0, "counts": 0, "lt": "lifetime-safety",
//       "if": {...}, "es": "static-storage", "fw": 1, "owners": 1},
//      {"origin": "body-fallback", "fi": 0, "l": 1, "c": 5, "p": 0,
//       "counts": 0, "owners": 3},
//      {"origin": "api-fallback", "fi": 0, "l": 0, "c": 0,
//       "f": <entity id>, "p": 0, "counts": 0, "owners": 4},
//      {"origin": "indirect-call", "fi": 0, "l": 6, "c": 3, "owners": 2}]}
//
// A charge is located as an obligation (its file always written), with its
// expansion and ordinal when they are not 0, and "origin" omitted for
// "body". A call has its callee as "f"; a fallback is located at the
// definition of its functions and has no "f", but for a function without a
// definition, located (line and column 0) in the first file its summary
// refers to, which "f" names. A body charge has its category, and "by",
// "if", "trusts" and "rp" as
// an obligation (the class it trusts one of "entities" with
// "owner_invariant", the declaration one with "trusted_at"). The other
// charges but indirect calls have
// the index of their row of "counts", which maps the name of each slot of
// ExportCounts to its count, omitted when 0. A
// call has what its argument knows as an argument of a summary does (its escape
// may also be "unchecked-annotation", for a callee that is not known, with the
// declaration trusted as "trusts"). The charges in code, and the fallbacks,
// have the index of the set of their owners in "owners"; the calls and the
// fallbacks, the sets of the roots of their bounds, cast and union slots in
// "roots" ({"cast": 2}, omitted when none), also sets of "owners". "entities"
// names the entities with a summary that the charges refer to, sorted by id
// (file and "internal" omitted when unknown and false; the file is that of the
// definition of a function or class, none without one; no "name", which reports
// decode from the USR of the entity, but for a declaration trusted unchecked
// that is not a contributor; an owner class that charges trust has where it is
// defined as "owner_invariant", and a declaration they trust unchecked where
// it is declared as "trusted_at", located as declarations, with
// "trusted_holder": true if it holds the pointer to a function or block
// called; such a declaration has no summary of its own, the summaries
// trusting it name it). "entities" also has every function with a definition,
// charged or not, as "defined": true (with its file), and "lists_defined":
// true says it does (version 22 on). "system_roots"
// lists the distinct sets of system roots of the translation units, each as
// {"roots": [...], "translation_units": 2} with the roots as a translation
// unit records them, sorted by roots (omitted when none). "annotations"
// (UnsafetyScoreResult::Annotations, omitted when none) lists each as a
// definition of a summary does, with the function it annotates (one of
// "entities") as "function", located where the function is defined, sorted
// by function, kind and parameter. "wrapv_translation_units" counts the
// translation units that define signed overflow, and
// "no_strict_aliasing_translation_units" those that drop the aliasing rules
// (each omitted when none);
// "extraction_configs" maps the fingerprint of each extraction configuration
// to the translation units that used it (omitted when empty). Old
// results without "owners", "entities", "system_roots" or
// "annotations" are read as having none. Keys with their default value are
// omitted. The rows and the sets of owners are sorted and
// unique, and the charges sorted by key and unique.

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
    if (C.Reported != ReportedUse::None)
      Obj[keys::Reported] = toString(C.Reported);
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
  if (!E.Name.empty())
    Obj["name"] = E.Name;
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
    if (R.ListsDefined)
      J.attribute("lists_defined", true);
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

static Object serializeResult(const UnsafetyScoreResult &R,
                              JSONFormat::EntityIdToJSONFn ToJSON) {
  std::string Text;
  {
    llvm::raw_string_ostream OS(Text);
    llvm::json::OStream J(OS);
    writeResult(R, J, ToJSON);
  }
  return std::move(*llvm::cantFail(llvm::json::parse(Text)).getAsObject());
}

/// Reads the location of a charge, written by serializeLocation.
static llvm::Error readLocation(const Object &Obj, size_t NumFiles,
                                ChargeLocation &At) {
  for (auto [Field, Key] :
       {std::pair{&At.File, keys::File}, std::pair{&At.Line, keys::Line},
        std::pair{&At.Column, keys::Column}}) {
    llvm::Expected<unsigned> Value = readUnsigned(Obj, Key);
    if (!Value)
      return Value.takeError();
    *Field = *Value;
  }
  if (At.File >= NumFiles)
    return makeSawButExpectedError(*Obj.get(keys::File),
                                   "a file index less than %zu", NumFiles);
  if (llvm::Error Err = readExpansion(Obj, At.Expansion))
    return Err;
  std::optional<unsigned> Ordinal;
  if (llvm::Error Err = readOptionalUnsigned(Obj, keys::Ordinal, Ordinal))
    return Err;
  At.Ordinal = Ordinal.value_or(0);
  return llvm::Error::success();
}

static llvm::Expected<ChargedObligation>
readCharge(const llvm::json::Value &V, size_t NumFiles, size_t NumRows,
           size_t NumOwners, JSONFormat::EntityIdFromJSONFn FromJSON) {
  const Object *Obj = V.getAsObject();
  if (!Obj)
    return makeSawButExpectedError(V, "an object");
  ChargedObligation C;
  if (const llvm::json::Value *Origin = Obj->get("origin")) {
    std::optional<llvm::StringRef> Name = Origin->getAsString();
    std::optional<ChargeOrigin> O =
        Name ? chargeOriginFromString(*Name) : std::nullopt;
    if (!O || *O == ChargeOrigin::Body)
      return makeSawButExpectedError(*Origin, "a charge origin, not 'body'");
    C.Origin = *O;
  }
  if (llvm::Error Err = readLocation(*Obj, NumFiles, C.At))
    return std::move(Err);

  // The keys each origin may have.
  llvm::SmallVector<llvm::StringRef, 12> Allowed = {
      "origin",        keys::File,    keys::Line, keys::Column,
      keys::Expansion, keys::Ordinal, "owners"};
  switch (C.Origin) {
  case ChargeOrigin::Body: {
    Allowed.append({keys::Category, "by", "if", "trusts", keys::Reported});
    const llvm::json::Value *Category = Obj->get(keys::Category);
    std::optional<llvm::StringRef> Name =
        Category ? Category->getAsString() : std::nullopt;
    std::optional<ObligationCategory> Cat =
        Name ? categoryFromString(*Name) : std::nullopt;
    if (!Cat)
      return makeSawButExpectedError(*Obj, "a category at key 'k'");
    C.Category = *Cat;
    if (const llvm::json::Value *By = Obj->get("by")) {
      std::optional<llvm::StringRef> ByName = By->getAsString();
      std::optional<Mechanism> M =
          ByName ? mechanismFromString(*ByName) : std::nullopt;
      if (!M || isConditional(*M) || *M == Mechanism::Exported)
        return makeSawButExpectedError(*By, "a mechanism");
      C.By = *M;
    }
    if (llvm::Error Err =
            readConditional(*Obj, C.By != Mechanism::None, "by", C.Conditional))
      return std::move(Err);
    if (llvm::Error Err =
            readTrusts(*Obj, C.Category, C.By, FromJSON, C.Trusts))
      return std::move(Err);
    if (llvm::Error Err = readReported(*Obj, C.Category, C.Reported))
      return std::move(Err);
    break;
  }
  case ChargeOrigin::Call: {
    Allowed.append({keys::Lifetime, keys::LifetimeOwner, "if", keys::Escape,
                    "trusts", keys::Into, keys::OpaqueBy, keys::Forwards});
    CallArgument A{0};
    if (llvm::Error Err = readKnowledge(
            *Obj, {Mechanism::StaticStorage, Mechanism::UncheckedAnnotation},
            /*IfWithLifetimeSafety=*/false, FromJSON, A))
      return std::move(Err);
    if (llvm::Error Err =
            readOptionalUnsigned(*Obj, keys::Forwards, A.Forwards))
      return std::move(Err);
    // What a `noescape` trusted unchecked decides names the declaration.
    if (const llvm::json::Value *Trusts = Obj->get("trusts")) {
      const Object *IdObj = Trusts->getAsObject();
      if (!IdObj || A.Escape != Mechanism::UncheckedAnnotation)
        return makeSawButExpectedError(
            *Trusts, "an entity id at key 'trusts', with 'es' being '%s'",
            toString(Mechanism::UncheckedAnnotation).str().c_str());
      llvm::Expected<EntityId> Id = FromJSON(*IdObj);
      if (!Id)
        return Id.takeError();
      C.Trusts = *Id;
    } else if (A.Escape == Mechanism::UncheckedAnnotation) {
      return makeSawButExpectedError(
          *Obj, "a key 'trusts', with 'es' being '%s'",
          toString(Mechanism::UncheckedAnnotation).str().c_str());
    }
    C.LifetimeBy = A.Lifetime;
    C.LifetimeTrusts = A.Owner;
    C.EscapeBy = A.Escape;
    C.IntoBy = A.Into;
    C.OpaqueBy = A.Opaque;
    C.Conditional = std::move(A.Conditional);
    C.Forwards = A.Forwards;
    [[fallthrough]];
  }
  case ChargeOrigin::BodyFallback:
  case ChargeOrigin::ApiFallback: {
    Allowed.append({keys::Param, "counts", "roots", keys::Callee});
    if (llvm::Error Err = readOptionalUnsigned(*Obj, keys::Param, C.Param))
      return std::move(Err);
    llvm::Expected<unsigned> Row = readUnsigned(*Obj, "counts");
    if (!Row)
      return Row.takeError();
    if (*Row >= NumRows)
      return makeSawButExpectedError(*Obj->get("counts"),
                                     "a row of counts less than %zu", NumRows);
    C.Counts = *Row;
    if (const llvm::json::Value *Roots = Obj->get("roots")) {
      const Object *RootsObj = Roots->getAsObject();
      if (!RootsObj)
        return makeSawButExpectedError(*Roots, "an object at key 'roots'");
      for (const auto &[Key, Value] : *RootsObj) {
        // The rooted slots are named as their categories.
        std::optional<ObligationCategory> Cat = categoryFromString(Key);
        std::optional<unsigned> I = Cat ? getRootedSlot(*Cat) : std::nullopt;
        std::optional<uint64_t> Set = Value.getAsUINT64();
        if (!I || !Set || *Set >= NumOwners)
          return makeSawButExpectedError(
              *Roots,
              "a set of owners less than %zu for each of 'bounds', 'cast' "
              "and 'union'",
              NumOwners);
        C.Roots[*I] = static_cast<unsigned>(*Set);
      }
    }
    break;
  }
  case ChargeOrigin::IndirectCall:
    Allowed.push_back(keys::Callee);
    break;
  }
  for (const auto &[Key, Value] : *Obj)
    if (!llvm::is_contained(Allowed, llvm::StringRef(Key)))
      return makeSawButExpectedError(*Obj, "no key '%s' in a charge from '%s'",
                                     Key.str().c_str(),
                                     toString(C.Origin).str().c_str());
  if (Obj->get(keys::Callee)) {
    const Object *Callee = Obj->getObject(keys::Callee);
    if (!Callee)
      return makeSawButExpectedError(*Obj, "an entity id at key 'f'");
    llvm::Expected<EntityId> Id = FromJSON(*Callee);
    if (!Id)
      return Id.takeError();
    C.Callee = *Id;
  }
  if (llvm::Error Err = readOptionalUnsigned(*Obj, "owners", C.Owners))
    return std::move(Err);
  if (C.Owners && *C.Owners >= NumOwners)
    return makeSawButExpectedError(*Obj->get("owners"),
                                   "a set of owners less than %zu", NumOwners);
  return C;
}

/// Calls \p F with each element of the array at \p Key of a result split
/// into \p Obj and \p Raw, parsed one at a time if it is kept as text.
static llvm::Error
forEachElement(const Object &Obj, const JSONFormat::RawMembers &Raw,
               llvm::StringRef Key, bool Required,
               llvm::function_ref<llvm::Error(const llvm::json::Value &)> F) {
  if (std::optional<JSONFormat::LazyArray> A =
          JSONFormat::LazyArray::get(Obj, Raw, Key))
    return A->forEach(
        [&](size_t, const llvm::json::Value &Element) { return F(Element); });
  const llvm::json::Value *V = Obj.get(Key);
  if (V)
    return makeSawButExpectedError(*V, "an array at key '%s'",
                                   Key.str().c_str());
  if (!Raw.Members.contains(Key) && !Required)
    return llvm::Error::success();
  return makeSawButExpectedError(Obj, "an array at key '%s'",
                                 Key.str().c_str());
}

static llvm::Expected<std::unique_ptr<AnalysisResult>>
deserializeResult(const Object &Obj, const JSONFormat::RawMembers &Raw,
                  JSONFormat::EntityIdFromJSONFn FromJSON) {
  auto Result = std::make_unique<UnsafetyScoreResult>();
  using llvm::json::Value;
  auto Files = [&](const Value &F) -> llvm::Error {
    std::optional<llvm::StringRef> Path = F.getAsString();
    if (!Path)
      return makeSawButExpectedError(F, "a string");
    if (!Result->Files.empty() && Result->Files.back() >= *Path)
      return makeSawButExpectedError(F, "a file after '%s'",
                                     Result->Files.back().c_str());
    Result->Files.push_back(Path->str());
    return llvm::Error::success();
  };
  auto Counts = [&](const Value &V) -> llvm::Error {
    llvm::Expected<ExportCounts> Row = readCounts(V);
    if (!Row)
      return Row.takeError();
    if (!Result->Counts.empty() && !(Result->Counts.back() < *Row))
      return makeSawButExpectedError(V, "rows of counts sorted and unique");
    Result->Counts.push_back(*Row);
    return llvm::Error::success();
  };
  auto Owners = [&](const Value &V) -> llvm::Error {
    const Array *Ids = V.getAsArray();
    if (!Ids || Ids->empty())
      return makeSawButExpectedError(V, "a non-empty array of entity ids");
    std::vector<EntityId> Set;
    for (const Value &IdValue : *Ids) {
      const Object *IdObj = IdValue.getAsObject();
      if (!IdObj)
        return makeSawButExpectedError(IdValue, "an entity id");
      llvm::Expected<EntityId> Id = FromJSON(*IdObj);
      if (!Id)
        return Id.takeError();
      if (!Set.empty() && !(Set.back() < *Id))
        return makeSawButExpectedError(IdValue, "entity ids sorted and unique");
      Set.push_back(*Id);
    }
    if (!Result->Owners.empty() && !(Result->Owners.back() < Set))
      return makeSawButExpectedError(V, "sets of owners sorted and unique");
    Result->Owners.push_back(std::move(Set));
    return llvm::Error::success();
  };
  auto Entities = [&](const Value &V) -> llvm::Error {
    const Object *E = V.getAsObject();
    const Object *IdObj = E ? E->getObject("id") : nullptr;
    if (!IdObj)
      return makeSawButExpectedError(V, "an entity with an 'id'");
    std::string Name;
    if (const Value *NameValue = E->get("name")) {
      std::optional<llvm::StringRef> N = NameValue->getAsString();
      if (!N || N->empty())
        return makeSawButExpectedError(*NameValue,
                                       "a non-empty string at key 'name'");
      Name = N->str();
    }
    llvm::Expected<EntityId> Id = FromJSON(*IdObj);
    if (!Id)
      return Id.takeError();
    ChargedEntity Entity{*Id, std::move(Name), std::nullopt, false};
    if (llvm::Error Err = readOptionalUnsigned(*E, keys::File, Entity.File))
      return Err;
    if (Entity.File && *Entity.File >= Result->Files.size())
      return makeSawButExpectedError(*E->get(keys::File),
                                     "a file index less than %zu",
                                     Result->Files.size());
    for (auto [Key, Field] :
         {std::pair{"internal", &Entity.Internal},
          std::pair{"trusted_holder", &Entity.TrustedHolder},
          std::pair{"defined", &Entity.Defined}}) {
      const Value *Flag = E->get(Key);
      if (!Flag)
        continue;
      std::optional<bool> B = Flag->getAsBoolean();
      if (!B)
        return makeSawButExpectedError(*Flag, "a boolean at key '%s'", Key);
      *Field = *B;
    }
    for (auto [Key, Field] :
         {std::pair{"owner_invariant", &Entity.OwnerInvariant},
          std::pair{"trusted_at", &Entity.TrustedAt}}) {
      const Value *At = E->get(Key);
      if (!At)
        continue;
      const Object *AtObj = At->getAsObject();
      if (!AtObj)
        return makeSawButExpectedError(*At, "an object at key '%s'", Key);
      llvm::Expected<DeclarationLocation> D =
          readLocation(*AtObj, Result->Files.size());
      if (!D)
        return D.takeError();
      *Field = *D;
    }
    if (Entity.TrustedHolder && !Entity.TrustedAt)
      return makeSawButExpectedError(
          V, "an entity with 'trusted_holder' only with 'trusted_at'");
    if (Entity.Defined && !Entity.File)
      return makeSawButExpectedError(
          V, "an entity with 'defined' only with a file at key '%s'",
          keys::File.data());
    if (!Result->Entities.empty() && !(Result->Entities.back().Id < Entity.Id))
      return makeSawButExpectedError(V, "entities sorted by id and unique");
    Result->Entities.push_back(std::move(Entity));
    return llvm::Error::success();
  };
  auto Charges = [&](const Value &V) -> llvm::Error {
    llvm::Expected<ChargedObligation> C =
        readCharge(V, Result->Files.size(), Result->Counts.size(),
                   Result->Owners.size(), FromJSON);
    if (!C)
      return C.takeError();
    if (C->Trusts) {
      const ChargedEntity *E = Result->getEntity(*C->Trusts);
      bool Owner = C->By == Mechanism::OwnerInvariant;
      if (!E ||
          !(Owner ? E->OwnerInvariant.has_value() : E->TrustedAt.has_value()))
        return makeSawButExpectedError(
            V, "a charge trusting one of 'entities' with a key '%s'",
            Owner ? "owner_invariant" : "trusted_at");
    }
    if (C->LifetimeTrusts) {
      const ChargedEntity *E = Result->getEntity(*C->LifetimeTrusts);
      if (!E || !E->OwnerInvariant)
        return makeSawButExpectedError(
            V, "a charge trusting one of 'entities' with a key "
               "'owner_invariant'");
    }
    if (!Result->Charges.empty() && !(Result->Charges.back().key() < C->key()))
      return makeSawButExpectedError(V, "charges sorted by key and unique");
    Result->Charges.push_back(std::move(*C));
    return llvm::Error::success();
  };
  auto SystemRoots = [&](const Value &SetValue) -> llvm::Error {
    const Object *Set = SetValue.getAsObject();
    const Value *Roots = Set ? Set->get("roots") : nullptr;
    std::optional<uint64_t> Count =
        Set ? Set->getInteger("translation_units") : std::nullopt;
    if (!Roots || !Count || !*Count ||
        *Count > std::numeric_limits<unsigned>::max())
      return makeSawButExpectedError(
          SetValue, "an object with 'roots' and 'translation_units'");
    SystemRootSet S;
    S.TranslationUnits = static_cast<unsigned>(*Count);
    if (llvm::Error Err = readRoots(*Roots, S.Roots))
      return Err;
    if (!Result->SystemRoots.empty() &&
        !(Result->SystemRoots.back().Roots < S.Roots))
      return makeSawButExpectedError(SetValue,
                                     "sets of system roots sorted and unique");
    Result->SystemRoots.push_back(std::move(S));
    return llvm::Error::success();
  };
  auto Annotations = [&](const Value &AV) -> llvm::Error {
    llvm::Expected<CheckedAnnotation> A = readAnnotation(AV);
    if (!A)
      return A.takeError();
    llvm::Expected<DeclarationLocation> At =
        readLocation(*AV.getAsObject(), Result->Files.size());
    if (!At)
      return At.takeError();
    const Object *FunctionObj = AV.getAsObject()->getObject("function");
    if (!FunctionObj)
      return makeSawButExpectedError(
          AV, "an annotation with an entity id at key 'function'");
    llvm::Expected<EntityId> Function = FromJSON(*FunctionObj);
    if (!Function)
      return Function.takeError();
    if (!Result->getEntity(*Function))
      return makeSawButExpectedError(
          AV, "an annotation of a function among 'entities'");
    AnnotationRecord R{*Function, *At, *A};
    if (!Result->Annotations.empty() &&
        std::make_tuple(Result->Annotations.back().Function,
                        Result->Annotations.back().Annotation.key()) >=
            std::make_tuple(R.Function, R.Annotation.key()))
      return makeSawButExpectedError(
          AV, "annotations sorted by function, kind and parameter, and "
              "unique");
    Result->Annotations.push_back(R);
    return llvm::Error::success();
  };
  // In dependency order: each reads what the ones before it read.
  if (llvm::Error Err = forEachElement(Obj, Raw, "files", true, Files))
    return std::move(Err);
  if (llvm::Error Err = forEachElement(Obj, Raw, "counts", true, Counts))
    return std::move(Err);
  if (llvm::Error Err = forEachElement(Obj, Raw, "owners", false, Owners))
    return std::move(Err);
  if (llvm::Error Err = forEachElement(Obj, Raw, "entities", false, Entities))
    return std::move(Err);
  if (llvm::Error Err = forEachElement(Obj, Raw, "charges", true, Charges))
    return std::move(Err);
  if (llvm::Error Err =
          forEachElement(Obj, Raw, "system_roots", false, SystemRoots))
    return std::move(Err);
  if (llvm::Error Err =
          forEachElement(Obj, Raw, "annotations", false, Annotations))
    return std::move(Err);
  if (const Value *V = Obj.get("extraction_configs")) {
    const Object *Counts = V->getAsObject();
    if (!Counts)
      return makeSawButExpectedError(*V,
                                     "an object at key 'extraction_configs'");
    for (const auto &[Fingerprint, Count] : *Counts) {
      std::optional<uint64_t> N = Count.getAsUINT64();
      if (!N || !*N || *N > std::numeric_limits<unsigned>::max())
        return makeSawButExpectedError(
            Count,
            "a positive count of translation units in 'extraction_configs'");
      Result->ExtractionConfigs[Fingerprint.str()] = static_cast<unsigned>(*N);
    }
  }
  if (const Value *Listed = Obj.get("lists_defined")) {
    std::optional<bool> B = Listed->getAsBoolean();
    if (!B)
      return makeSawButExpectedError(*Listed,
                                     "a boolean at key 'lists_defined'");
    Result->ListsDefined = *B;
  }
  for (auto [Key, Count] :
       {std::pair{"wrapv_translation_units", &Result->SignedOverflowDefined},
        std::pair{"no_strict_aliasing_translation_units",
                  &Result->RelaxedAliasing}}) {
    const Value *V = Obj.get(Key);
    if (!V)
      continue;
    std::optional<uint64_t> N = V->getAsUINT64();
    if (!N || !*N || *N > std::numeric_limits<unsigned>::max())
      return makeSawButExpectedError(
          *V, ("a positive count at key '" + llvm::Twine(Key) + "'").str());
    *Count = static_cast<unsigned>(*N);
  }
  return std::move(Result);
}

static llvm::Expected<std::unique_ptr<AnalysisResult>>
deserializeResult(const Object &Obj, JSONFormat::EntityIdFromJSONFn FromJSON) {
  return deserializeResult(Obj, JSONFormat::RawMembers(), FromJSON);
}

static void writeResultHook(const AnalysisResult &R, llvm::json::OStream &J,
                            JSONFormat::EntityIdToJSONFn ToJSON) {
  writeResult(static_cast<const UnsafetyScoreResult &>(R), J, ToJSON);
}

// A result is written and read one element at a time (see writeResult): the
// large members are kept as text when it is read from a file.
static JSONFormat::AnalysisResultRegistry::Add<UnsafetyScoreResult>
    RegisterResult(serializeResult, deserializeResult,
                   {writeResultHook,
                    deserializeResult,
                    {"annotations", "charges", "counts", "entities", "files",
                     "owners"}});

namespace clang::ssaf {
// NOLINTNEXTLINE(misc-use-internal-linkage)
volatile int UnsafetyScoreJSONFormatAnchorSource = 0;
} // namespace clang::ssaf
