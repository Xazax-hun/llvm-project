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
//   o     obligations      ks    categories       t     this
//   x     calls            p     param            fw    forwards
//   d     definition       ps    params           op    opaque
//   fi    file             ex    export           u     unknown
//   l     line             f     callee           lt    lifetime
//   c     column           n     ordinal          es    escape
//   e     expansion        cnt   count            in    into
//   ne    noescape         nn    nonnull_result   ec    export counts
//   tl    tally            tlx   other tallies    g     group (code)
//
// The whole-program result uses the same keys for what it shares with
// summaries (locations, "f", "p", "k", "fw", "lt", "es", "in", "cnt",
// "g"), and words for the rest. The comments below name keys by what they
// stand for.
//
// A summary:
//
//   {"fs": [<entity id>, <entity id>],
//    "o": [{"k": "null", "l": 3, "c": 5, "n": 1, "by": "known-non-null"},
//          {"k": "null", "fi": 1, "l": 4, "c": 9, "by": "sanitizer"},
//          {"k": "escape", "l": 6, "c": 7, "p": 0}],
//    "ec": [{"p": 0, "lifetime": 2, "bounds": 1},
//           {"p": "this", "escape-into": 1},
//           {"ps": [0, 1], "lifetime-opaque": 1}],
//    "x": [{"f": <entity id>, "l": 4, "c": 3, "n": 1,
//           "a": [{"lt": "lifetime-safety", "es": "static-storage",
//                  "in": "own-storage", "fw": 1},
//                 {"p": 3, "fw": "this"}],
//           "t": {"lt": "static-storage"}},
//          {"kind": "virtual", "f": <entity id>, "l": 9, "c": 5,
//           "a": [{"u": "pointer", "ne": <entity id>}],
//           "t": {"u": "reference"}}],
//    "address_taken": [<entity id>],
//    "owner_invariant": {"l": 1, "c": 21},
//    "trusted_declarations": [{"decl": <entity id>, "name": "ext", "l": 2,
//                              "c": 6}],
//    "d": {"l": 1, "c": 5, "visibility": "external", "virtual": true,
//          "annotations": [{"kind": "noescape", "p": 0,
//                           "param_name": "p"}]},
//    "internal": true}
//
// and the summary of the marker entity of a translation unit
// (TranslationUnitMarkerUSR) has nothing but
//
//   {"fs": [], "o": [],
//    "translation_unit": {"system_roots": [
//      {"path": "/path/sdk", "kind": "sysroot"},
//      {"path": "/path/toolchain/include", "kind": "builtin"}]}}
//
// its system roots (TranslationUnitFacts) sorted by path and unique, each
// with its kind ("sysroot", "builtin", "toolchain-libcxx", "driver",
// "given").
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
// by the linker without the marker of their translation units.
//
// A parameter (param, params, forwards) is its
// index, or "this" for the implicit object (ImplicitObjectParam). (The
// whole-program result below still writes ImplicitObjectParam as
// 4294967295, and an annotation's param is always an index.)
//
// An entry of the obligations is a run of obligations: those of each of its
// categories at its location whose ordinals are the ordinal (omitted when
// zero) up to the ordinal + count - 1 (count omitted when 1, and the
// ordinals less than 2^30, which bounds the count), and that are otherwise
// the same. Its categories are its category, or categories (at least two,
// in the order of ObligationCategory).
// The writer joins what it can (in any order of the obligations), and the
// reader expands the runs into obligations sorted by key, so a summary does
// not depend on the order in which its obligations were found. Runs may
// overlap: the obligations they give are kept as given, even with the same
// key (the writer keeps duplicate obligations, which the extractor never
// makes, as separate runs, as the summary has them).
//
// "by" is omitted when nothing decided the
// verdict, i.e. the obligation is unsafe. An exported obligation has how it
// is exported as its export unless it is "argument", and the parameter it
// depends on, if any, as its param, or else, for an opaque export, the
// parameters it depends on as its params (sorted); its "by": "exported" is
// omitted, as only an exported obligation has either key. A Null or
// Lifetime obligation decided by "owner-invariant" names the owner class it
// trusts as "trusts" (Obligation::Trusts), and a Null obligation decided by
// "unchecked-annotation" the declaration it trusts; nothing else has it.
//
// Exported obligations are counted rather than located, as the
// whole-program step only counts them (the calls are where they are
// charged): "ec" (omitted when empty) has a row for each parameter, "p",
// and for each set of parameters an Opaque export without one depends on,
// "ps" (sorted), with the count of each slot of ExportCounts by its name
// ("lifetime", "lifetime-opaque", "bounds", "cast", "union", "escape",
// "escape-opaque", "escape-into"; omitted when 0), the rows sorted by
// parameter, then by set, and unique. An Escape obligation exported as the
// very value of a parameter declared `noescape` (with an annotation in the
// definition) stays located, an obligation with its param: the
// whole-program step charges it in the body if the annotation is trusted.
// Merged copies of an entity, which are the same code, keep the larger
// count of each slot.
//
// Everything is located by its file, the index of a file in the files
// (omitted when 0), line and column. A call is located as an obligation is.
// (An array, [file, line, column], was measured to be larger as the
// summaries are pretty-printed, one element per line.) Its "kind" is
// omitted when "direct". Its nonnull_result names the declaration of a
// callee the translation unit does not define trusted for its non-null
// result (CallSite::NonNullResult).
//
// What conditional mechanisms would decide, if they are in force, is listed
// (when "by" is omitted and there is any) as
//
//   "if": {"webkit-checked": "trapped", "webkit-ref-counted": "discharged"}
//
// mapping each mechanism to the verdict it decides.
// An argument lists them likewise when its lifetime is omitted.
//
// An obligation, a call or a definition in a macro has its expansion key
// (Obligation::Expansion) as its expansion, 16 hexadecimal digits (a
// string: JSON numbers above 2^53 are not exact everywhere). "visibility"
// is omitted when "discardable" (the most frequent: inline functions and
// template instantiations), "virtual" when false, the definition for a
// contributor that is not a function with a body. "annotations"
// (FunctionDefinition::Annotations), omitted when empty, are sorted by kind
// and parameter, each with "trusted": false and why as "reason" (omitted
// when unknown) if it is not trusted; their kind is "noescape" or
// "lifetimebound" (whose param is 4294967295 for the implicit object
// parameter).
//
// A summary does not name its entity: reports decode the name from the USR
// of the entity (getReadableNameFromUSR in UnsafetyScoreReport.h), and its
// file is that of its definition. "internal" is omitted when false.
//
// Linking merges the copies of an entity without knowing the paths of the
// files (see mergeSummaries): where copies are defined, declare an
// annotated parameter or define an owner class in different files, the
// merged summary keeps the others as candidates, "elsewhere" in the
// definition, in an annotation and in "owner_invariant" (locations, one
// per file, sorted by file, none in the file of the location they are with;
// omitted when none, which is all but always). The whole-program step takes
// the first by path, line, column and expansion.
//
// The calls and "address_taken" are omitted when empty; so are, in a call,
// the callee for an indirect call, and the args, and in an argument every
// key that has its default value. A call only records the arguments it
// knows something about, so an argument has at least one of lifetime,
// "if", escape, into, forwards (with opaque: true if it is only computed
// from the parameter) and unknown (CallArgument::IfUnknown, what
// it passes a callee that may not be known: "pointer" or "reference"; with
// it, noescape names the declaration whose `noescape` is
// trusted, CallArgument::NoEscape). The arguments of a call are sorted by
// parameter: the args are those of explicit parameters, each with its param
// unless it is its position in the args (and the reader rejects a param
// that is), and this that of the implicit object, without param.
// "owner_invariant", omitted for a contributor that is not an owner class
// (UnsafetyScoreEntitySummary:: OwnerInvariant), is where the class is defined.
// "trusted_declarations" (TrustedDeclarations, omitted when empty, in any
// order, sorted when read) lists each declaration obligations trust unchecked
// as "decl", with its "name", "internal" and "holder" (omitted when false) and
// where the contributor sees it, located as an obligation is. Entity ids are
// written as the JSON format writes them, so the linker can rewrite them.
//
// A metric-only summary (`--ssaf-unsafety-detail=metric`, see Metric-only
// summaries in UnsafetyScore.h) has its tally instead of the obligations
// (whose key it omits when it has a tally):
//
//   {"fs": [<entity id>],
//    "tl": {"null": {"unsafe": 2, "known-non-null": 1},
//           "overflow": {"trapv": 1}},
//    "tlx": [{"k": "lifetime", "by": "owner-invariant", "trusts": <id>,
//             "cnt": 2},
//            {"k": "lifetime", "if": {"webkit-checked": "trapped"}},
//            {"k": "escape", "p": 0}],
//    "g": <entity id>,
//    "ec": [...], "x": [{"f": <entity id>, "n": 3}], "d": {}}
//
// "tl" counts, by category, then by outcome ("unsafe", or the mechanism that
// decides them), the obligations that have nothing but a category and what
// decides them; "tlx" the others, as runs of obligations without location
// (with "trusts", "if", or, for an escape exported as the very value of a
// parameter declared `noescape`, its param). "g" is the entity of the code
// the contributor shares with others (UnsafetyScoreEntitySummary::Group). A
// call, a definition, an owner class and a declaration trusted unchecked are
// located by file only: without line and column (and expansion); the
// ordinal of a call is its position among the calls of the body. The
// marker of the translation unit has "detail": "metric" in its
// translation_unit.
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
constexpr llvm::StringLiteral Count = "cnt";
constexpr llvm::StringLiteral Category = "k";
constexpr llvm::StringLiteral Categories = "ks";
constexpr llvm::StringLiteral Param = "p";
constexpr llvm::StringLiteral Params = "ps";
constexpr llvm::StringLiteral Export = "ex";
constexpr llvm::StringLiteral Callee = "f";
constexpr llvm::StringLiteral Args = "a";
constexpr llvm::StringLiteral This = "t";
constexpr llvm::StringLiteral Forwards = "fw";
constexpr llvm::StringLiteral Opaque = "op";
constexpr llvm::StringLiteral Unknown = "u";
constexpr llvm::StringLiteral Lifetime = "lt";
constexpr llvm::StringLiteral Escape = "es";
constexpr llvm::StringLiteral Into = "in";
constexpr llvm::StringLiteral NoEscape = "ne";
constexpr llvm::StringLiteral NonNullResult = "nn";
constexpr llvm::StringLiteral ExportCounts = "ec";
constexpr llvm::StringLiteral Tally = "tl";
constexpr llvm::StringLiteral TallyOthers = "tlx";
constexpr llvm::StringLiteral Group = "g";
} // namespace keys

/// The outcome of a tally of obligations nothing decides.
constexpr llvm::StringLiteral UnsafeOutcome = "unsafe";

/// Writes the line and column \p Line, \p Column of a location, unless both
/// are 0: a metric-only summary only locates by file.
static void serializeLineColumn(Object &Obj, unsigned Line, unsigned Column) {
  if (!Line && !Column)
    return;
  Obj[keys::Line] = Line;
  Obj[keys::Column] = Column;
}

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
  serializeLineColumn(Obj, L.Line, L.Column);
  serializeExpansion(Obj, L.Expansion);
}

/// Writes the parameter \p P of a summary: "this" for ImplicitObjectParam,
/// otherwise its index.
static llvm::json::Value serializeParam(unsigned P) {
  if (P == ImplicitObjectParam)
    return "this";
  return P;
}

static Array serializeParams(llvm::ArrayRef<unsigned> Params) {
  Array Result;
  for (unsigned P : Params)
    Result.push_back(serializeParam(P));
  return Result;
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

/// The ordinals of a run are less than this, which bounds how many
/// obligations a run stands for.
static constexpr unsigned MaxRunOrdinal = 1u << 30;

static bool sameLocation(const Obligation &A, const Obligation &B) {
  return std::tie(A.File, A.Line, A.Column, A.Expansion) ==
         std::tie(B.File, B.Line, B.Column, B.Expansion);
}

/// \returns whether the obligations \p A and \p B are the same but for their
/// category and ordinal.
static bool sameButKey(const Obligation &A, const Obligation &B) {
  return std::tie(A.File, A.Line, A.Column, A.Expansion, A.By, A.Conditional,
                  A.Export, A.Param, A.Params, A.Trusts) ==
         std::tie(B.File, B.Line, B.Column, B.Expansion, B.By, B.Conditional,
                  B.Export, B.Param, B.Params, B.Trusts);
}

/// Writes the run of obligations of \p Categories that are \p First but for
/// their category and ordinal, \p Count of each from the ordinal of
/// \p First.
static Object serializeRun(const Obligation &First,
                           llvm::ArrayRef<ObligationCategory> Categories,
                           unsigned Count,
                           JSONFormat::EntityIdToJSONFn ToJSON) {
  Object Obj;
  if (Categories.size() == 1) {
    Obj[keys::Category] = toString(Categories.front());
  } else {
    Array Names;
    for (ObligationCategory C : Categories)
      Names.push_back(toString(C));
    Obj[keys::Categories] = std::move(Names);
  }
  serializeFile(Obj, First.File);
  Obj[keys::Line] = First.Line;
  Obj[keys::Column] = First.Column;
  if (First.Ordinal)
    Obj[keys::Ordinal] = First.Ordinal;
  if (Count != 1)
    Obj[keys::Count] = Count;
  if (First.By != Mechanism::None && First.By != Mechanism::Exported)
    Obj["by"] = toString(First.By);
  if (First.By == Mechanism::Exported && First.Export != ExportKind::Argument)
    Obj[keys::Export] = toString(First.Export);
  if (First.Param)
    Obj[keys::Param] = serializeParam(*First.Param);
  if (!First.Params.empty())
    Obj[keys::Params] = serializeParams(First.Params);
  serializeConditional(Obj, First.Conditional);
  serializeExpansion(Obj, First.Expansion);
  if (First.Trusts)
    Obj["trusts"] = ToJSON(*First.Trusts);
  return Obj;
}

/// Writes \p Obligations as runs: the obligations of one category at one
/// location with consecutive ordinals and the same verdict are one run, and
/// the runs of several categories at one location with the same ordinals
/// and verdict are one. Sorted by location, ordinal and categories; the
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
    return std::tie(L->File, L->Line, L->Column, L->Expansion, L->Category,
                    L->Ordinal) < std::tie(R->File, R->Line, R->Column,
                                           R->Expansion, R->Category,
                                           R->Ordinal);
  });
  struct Run {
    const Obligation *First;
    unsigned Count;
    llvm::SmallVector<ObligationCategory, 3> Categories;
  };
  // The runs of one category, sorted as the obligations.
  std::vector<Run> Single;
  for (const Obligation *O : Sorted) {
    if (!Single.empty()) {
      Run &Last = Single.back();
      if (Last.First->Category == O->Category &&
          uint64_t(Last.First->Ordinal) + Last.Count == O->Ordinal &&
          sameButKey(*Last.First, *O)) {
        ++Last.Count;
        continue;
      }
    }
    Single.push_back({O, 1, {O->Category}});
  }
  // Those of several categories at one location joined, in the order of
  // their first category.
  std::vector<Run> Runs;
  std::map<std::pair<unsigned, unsigned>, llvm::SmallVector<size_t, 1>>
      AtOrdinal;
  for (size_t I = 0; I < Single.size(); ++I) {
    const Obligation &O = *Single[I].First;
    if (I && !sameLocation(O, *Single[I - 1].First))
      AtOrdinal.clear();
    llvm::SmallVector<size_t, 1> &Same =
        AtOrdinal[{O.Ordinal, Single[I].Count}];
    // The categories of a run are increasing (and duplicate obligations
    // stay apart).
    auto It = llvm::find_if(Same, [&](size_t R) {
      return Runs[R].Categories.back() < O.Category &&
             sameButKey(*Runs[R].First, O);
    });
    if (It != Same.end()) {
      Runs[*It].Categories.push_back(O.Category);
      continue;
    }
    Same.push_back(Runs.size());
    Runs.push_back(std::move(Single[I]));
  }
  llvm::stable_sort(Runs, [](const Run &L, const Run &R) {
    const Obligation &A = *L.First, &B = *R.First;
    return std::tie(A.File, A.Line, A.Column, A.Expansion, A.Ordinal) <
           std::tie(B.File, B.Line, B.Column, B.Expansion, B.Ordinal);
  });
  Array Result;
  for (const Run &R : Runs)
    Result.push_back(serializeRun(*R.First, R.Categories, R.Count, ToJSON));
  return Result;
}

static llvm::json::Value serializeCount(uint64_t N) {
  constexpr uint64_t Exact = uint64_t(1) << 53;
  if (N <= Exact)
    return static_cast<int64_t>(N);
  return std::to_string(N);
}

static llvm::Expected<uint64_t> readCount(const llvm::json::Value &V) {
  if (std::optional<int64_t> Int = V.getAsInteger(); Int && *Int > 0)
    return static_cast<uint64_t>(*Int);
  uint64_t N = 0;
  if (std::optional<llvm::StringRef> Str = V.getAsString();
      Str && !Str->getAsInteger(10, N) && N > (uint64_t(1) << 53))
    return N;
  return makeSawButExpectedError(
      V, "a positive count, as a string of digits above 2^53");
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
  serializeConditional(Arg, A.Conditional);
  if (A.Escape != Mechanism::None)
    Arg[keys::Escape] = toString(A.Escape);
  if (A.Into != Mechanism::None)
    Arg[keys::Into] = toString(A.Into);
  if (A.Forwards)
    Arg[keys::Forwards] = serializeParam(*A.Forwards);
  if (A.ForwardsOpaque)
    Arg[keys::Opaque] = true;
  if (A.IfUnknown)
    Arg[keys::Unknown] = toString(*A.IfUnknown);
  if (A.NoEscape)
    Arg[keys::NoEscape] = ToJSON(*A.NoEscape);
  return Arg;
}

/// Writes the row of counts \p Row into \p Obj, each slot by its name,
/// omitted when 0.
static void serializeCounts(Object &Obj, const ExportCounts &Row) {
  for (unsigned I = 0; I < ExportCounts::NumSlots; ++I) {
    auto S = static_cast<ExportCounts::Slot>(I);
    if (Row[S])
      Obj[ExportCounts::getName(S)] = serializeCount(Row[S]);
  }
}

/// Writes the tally \p Tally of a metric-only summary into \p Result: the
/// counts that only have a category and what decides them as "tl", by
/// category, then by outcome; the others as "tlx".
static void serializeTally(Object &Result,
                           const std::vector<ObligationTally> &Tally,
                           JSONFormat::EntityIdToJSONFn ToJSON) {
  Object Plain;
  Array Others;
  for (const ObligationTally &T : Tally) {
    if (T.Conditional.empty() && !T.Trusts && !T.Param) {
      llvm::json::Value &Row = Plain[toString(T.Category)];
      if (!Row.getAsObject())
        Row = Object();
      (*Row.getAsObject())[T.By == Mechanism::None
                               ? llvm::StringRef(UnsafeOutcome)
                               : toString(T.By)] = serializeCount(T.Count);
      continue;
    }
    Object Obj{{keys::Category, toString(T.Category)}};
    if (T.By != Mechanism::None && T.By != Mechanism::Exported)
      Obj["by"] = toString(T.By);
    if (T.Param)
      Obj[keys::Param] = serializeParam(*T.Param);
    serializeConditional(Obj, T.Conditional);
    if (T.Trusts)
      Obj["trusts"] = ToJSON(*T.Trusts);
    if (T.Count != 1)
      Obj[keys::Count] = serializeCount(T.Count);
    Others.push_back(std::move(Obj));
  }
  if (!Plain.empty())
    Result[keys::Tally] = std::move(Plain);
  if (!Others.empty())
    Result[keys::TallyOthers] = std::move(Others);
}

static Object serialize(const EntitySummary &S,
                        JSONFormat::EntityIdToJSONFn ToJSON) {
  const auto &Summary = static_cast<const UnsafetyScoreEntitySummary &>(S);
  if (Summary.FilePath)
    return Object{{"path", *Summary.FilePath}};
  Array Files;
  for (EntityId F : Summary.Files)
    Files.push_back(ToJSON(F));
  // The exported obligations, counted.
  std::map<unsigned, ExportCounts> For = Summary.ExportedFor;
  std::map<std::vector<unsigned>, ExportCounts> Several =
      Summary.ExportedForSeveral;
  for (const Obligation &O : Summary.Obligations)
    if (std::optional<ExportCounts::Slot> Slot =
            getCountedSlot(O, Summary.Definition)) {
      ExportCounts &Row = O.Param ? For[*O.Param] : Several[O.Params];
      Row[*Slot] = llvm::SaturatingAdd(Row[*Slot], uint64_t(1));
    }
  Object Result{{keys::Files, std::move(Files)}};
  // A metric-only summary has a tally instead, and omits the obligations
  // (it is recognized by what it does not locate).
  bool MetricOnly =
      !Summary.Tally.empty() || Summary.Group ||
      (Summary.Definition && !Summary.Definition->Line) ||
      llvm::any_of(Summary.Calls, [](const CallSite &C) { return !C.Line; });
  if (!Summary.Obligations.empty() || !MetricOnly)
    Result[keys::Obligations] = serializeObligations(
        Summary.Obligations,
        [&](const Obligation &O) {
          return getCountedSlot(O, Summary.Definition).has_value();
        },
        ToJSON);
  serializeTally(Result, Summary.Tally, ToJSON);
  if (Summary.Group)
    Result[keys::Group] = ToJSON(*Summary.Group);
  Array Counts;
  for (const auto &[Param, Row] : For) {
    Object Obj{{keys::Param, serializeParam(Param)}};
    serializeCounts(Obj, Row);
    Counts.push_back(std::move(Obj));
  }
  for (const auto &[Params, Row] : Several) {
    Object Obj{{keys::Params, serializeParams(Params)}};
    serializeCounts(Obj, Row);
    Counts.push_back(std::move(Obj));
  }
  if (!Counts.empty())
    Result[keys::ExportCounts] = std::move(Counts);

  Array Calls;
  for (const CallSite &C : Summary.Calls) {
    Object Obj;
    serializeLineColumn(Obj, C.Line, C.Column);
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
        Obj[keys::This] = std::move(Arg);
        continue;
      }
      if (A.Param != Args.size())
        Arg[keys::Param] = A.Param;
      Args.push_back(std::move(Arg));
    }
    if (!Args.empty())
      Obj[keys::Args] = std::move(Args);
    if (C.NonNullResult)
      Obj[keys::NonNullResult] = ToJSON(*C.NonNullResult);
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
    Object Obj{{"decl", ToJSON(D.Decl)}, {"name", D.Name}};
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
    Object Def;
    serializeLineColumn(Def, D->Line, D->Column);
    serializeFile(Def, D->File);
    if (D->Vis != FunctionVisibility::Discardable)
      Def["visibility"] = toString(D->Vis);
    serializeExpansion(Def, D->Expansion);
    if (D->Virtual)
      Def["virtual"] = true;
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
    if (TU->MetricOnly)
      Facts["detail"] = "metric";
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

/// Reads the line and column of \p Obj into \p Line and \p Column: both, or
/// neither for a location by file only (0, as serializeLineColumn writes
/// it).
static llvm::Error readLineColumn(const Object &Obj, unsigned &Line,
                                  unsigned &Column) {
  Line = Column = 0;
  if (!Obj.get(keys::Line) && !Obj.get(keys::Column))
    return llvm::Error::success();
  for (auto [Field, Key] :
       {std::pair{&Line, keys::Line}, std::pair{&Column, keys::Column}}) {
    llvm::Expected<unsigned> Value = readUnsigned(Obj, Key);
    if (!Value)
      return Value.takeError();
    *Field = *Value;
  }
  return llvm::Error::success();
}

/// Reads the location of a declaration from the keys "file", "line",
/// "column" and "expansion" of \p Obj.
static llvm::Expected<DeclarationLocation> readLocation(const Object &Obj,
                                                        size_t NumFiles) {
  DeclarationLocation L;
  if (llvm::Error Err = readLineColumn(Obj, L.Line, L.Column))
    return std::move(Err);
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
template <typename T>
static llvm::Error readConditional(const Object &Obj, bool Decided,
                                   llvm::StringRef DecidedKey, T &Out) {
  const llvm::json::Value *If = Obj.get("if");
  if (!If)
    return llvm::Error::success();
  const Object *Verdicts = If->getAsObject();
  if (!Verdicts)
    return makeSawButExpectedError(*If, "an object at key 'if'");
  if (Decided)
    return makeSawButExpectedError(*If, "no key 'if' with a key '%s'",
                                   DecidedKey.str().c_str());
  // Sorted, so that the summary is the same whatever the key order.
  std::vector<std::pair<llvm::StringRef, const llvm::json::Value *>> Entries;
  for (const auto &[Key, Value] : *Verdicts)
    Entries.push_back({Key, &Value});
  llvm::sort(Entries, llvm::less_first());
  for (auto [Name, Value] : Entries) {
    std::optional<Mechanism> M = mechanismFromString(Name);
    if (!M || !isConditional(*M))
      return makeSawButExpectedError(*If, "a conditional mechanism, not '%s'",
                                     Name.str().c_str());
    std::optional<llvm::StringRef> Verdict = Value->getAsString();
    if (Verdict != toString(getVerdict(*M)))
      return makeSawButExpectedError(*Value, "'%s'",
                                     toString(getVerdict(*M)).str().c_str());
    Out.addConditional(*M);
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

/// Reads the array of increasing parameters at \p Key of \p Obj, if there is
/// one, into \p Out ("this" being the last).
static llvm::Error readParams(const Object &Obj, llvm::StringRef Key,
                              std::vector<unsigned> &Out) {
  const llvm::json::Value *V = Obj.get(Key);
  if (!V)
    return llvm::Error::success();
  const Array *List = V->getAsArray();
  if (!List || List->empty())
    return makeSawButExpectedError(*V, "a non-empty array at key '%s'",
                                   Key.str().c_str());
  for (const llvm::json::Value &P : *List) {
    std::optional<unsigned> Param = readParam(P);
    if (!Param || (!Out.empty() && Out.back() >= *Param))
      return makeSawButExpectedError(
          P, "a parameter index greater than the previous one, or \"this\"");
    Out.push_back(*Param);
  }
  return llvm::Error::success();
}

/// Reads what an obligation (or body charge) of \p Category decided by \p By
/// trusts, at key "trusts" of \p Obj, into
/// \p Out: what trusting an annotation decides (trustsAnnotation) names what
/// it trusts, and only that: an owner class, Null and Lifetime obligations;
/// an annotation outside the link unit, Null and Escape obligations.
static llvm::Error readTrusts(const Object &Obj, ObligationCategory Category,
                              Mechanism By,
                              JSONFormat::EntityIdFromJSONFn FromJSON,
                              std::optional<EntityId> &Out) {
  if (const llvm::json::Value *Trusts = Obj.get("trusts")) {
    const Object *IdObj = Trusts->getAsObject();
    if (!IdObj || !trustsAnnotation(By))
      return makeSawButExpectedError(
          *Trusts, "an entity id at key 'trusts', with 'by' being '%s' or '%s'",
          toString(Mechanism::OwnerInvariant).str().c_str(),
          toString(Mechanism::UncheckedAnnotation).str().c_str());
    llvm::Expected<EntityId> Id = FromJSON(*IdObj);
    if (!Id)
      return Id.takeError();
    Out = *Id;
  }
  if (!trustsAnnotation(By))
    return llvm::Error::success();
  ObligationCategory Other = By == Mechanism::OwnerInvariant
                                 ? ObligationCategory::Lifetime
                                 : ObligationCategory::Escape;
  if (!Out || (Category != ObligationCategory::Null && Category != Other))
    return makeSawButExpectedError(
        Obj,
        "a null or %s obligation with a key 'trusts', with 'by' being '%s'",
        toString(Other).str().c_str(), toString(By).str().c_str());
  return llvm::Error::success();
}

/// Reads the obligation of category \p Category of the run \p Obj (see
/// readObligations), with the ordinal as written.
static llvm::Expected<Obligation>
readObligation(const Object *Obj, ObligationCategory Category, size_t NumFiles,
               JSONFormat::EntityIdFromJSONFn FromJSON) {
  Obligation O{Category, 0, 0, 0};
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
  } else if (Obj->get(keys::Param) || Obj->get(keys::Params)) {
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
  // An argument export is about a parameter; an into export is about the
  // object.
  if (O.By == Mechanism::Exported &&
      ((O.Export == ExportKind::Argument && !O.Param) ||
       (O.Export == ExportKind::Into &&
        (O.Param != ImplicitObjectParam ||
         O.Category != ObligationCategory::Escape))))
    return makeSawButExpectedError(
        *Obj, "an argument export with a parameter, or an escape into export "
              "with the implicit object parameter");
  // An opaque export without a parameter lists the ones it depends on.
  bool HasParams =
      O.By == Mechanism::Exported && O.Export == ExportKind::Opaque && !O.Param;
  if (const llvm::json::Value *Params = Obj->get(keys::Params)) {
    if (!HasParams)
      return makeSawButExpectedError(
          *Params, "a non-empty array at key 'ps', with an opaque export "
                   "without a key 'p'");
    if (llvm::Error Err = readParams(*Obj, keys::Params, O.Params))
      return std::move(Err);
  } else if (HasParams) {
    return makeSawButExpectedError(*Obj,
                                   "an opaque export with a key 'p' or 'ps'");
  }
  // What the function can check itself is charged in its body.
  if (O.By == Mechanism::Exported && !isCallerOnly(O.Category))
    return makeSawButExpectedError(
        *Obj,
        "an exported obligation of a category only the caller can "
        "guarantee, not '%s'",
        toString(O.Category).str().c_str());
  if (llvm::Error Err = readConditional(*Obj, O.By != Mechanism::None, "by", O))
    return std::move(Err);
  if (llvm::Error Err = readExpansion(*Obj, O.Expansion))
    return std::move(Err);
  if (llvm::Error Err = readTrusts(*Obj, O.Category, O.By, FromJSON, O.Trusts))
    return std::move(Err);
  return O;
}

/// \returns the obligation category named by the string \p V, if it is one.
static std::optional<ObligationCategory>
readCategory(const llvm::json::Value &V) {
  std::optional<llvm::StringRef> Name = V.getAsString();
  return Name ? categoryFromString(*Name) : std::nullopt;
}

/// Reads the runs of obligations of the array \p V (see serializeObligations)
/// into \p Out, sorted by key. The ordinals of a run must be less than
/// MaxRunOrdinal.
static llvm::Error readObligations(const llvm::json::Value &V, size_t NumFiles,
                                   JSONFormat::EntityIdFromJSONFn FromJSON,
                                   std::vector<Obligation> &Out) {
  const Array *Runs = V.getAsArray();
  if (!Runs)
    return makeSawButExpectedError(V, "an array of obligations");
  for (const llvm::json::Value &RunValue : *Runs) {
    const Object *Obj = RunValue.getAsObject();
    if (!Obj)
      return makeSawButExpectedError(RunValue, "an object");
    llvm::SmallVector<ObligationCategory, 3> Categories;
    const llvm::json::Value *One = Obj->get(keys::Category);
    const llvm::json::Value *Several = Obj->get(keys::Categories);
    if (One && Several)
      return makeSawButExpectedError(*Obj, "an object with a key 'k' or 'ks'");
    if (One) {
      std::optional<ObligationCategory> C = readCategory(*One);
      if (!C)
        return makeSawButExpectedError(*One, "an obligation category");
      Categories.push_back(*C);
    } else if (Several) {
      const Array *Names = Several->getAsArray();
      if (Names)
        for (const llvm::json::Value &Name : *Names) {
          std::optional<ObligationCategory> C = readCategory(Name);
          if (!C || (!Categories.empty() && Categories.back() >= *C)) {
            Names = nullptr;
            break;
          }
          Categories.push_back(*C);
        }
      if (!Names || Categories.size() < 2)
        return makeSawButExpectedError(
            *Several, "an array of at least two obligation categories, in "
                      "increasing order, at key 'ks'");
    } else {
      return makeSawButExpectedError(*Obj, "an object with a key 'k' or 'ks'");
    }
    std::optional<unsigned> Count;
    if (llvm::Error Err = readOptionalUnsigned(*Obj, keys::Count, Count))
      return Err;
    if (Count == 0u)
      return makeSawButExpectedError(*Obj->get(keys::Count),
                                     "a positive count at key 'cnt'");
    for (ObligationCategory C : Categories) {
      llvm::Expected<Obligation> O = readObligation(Obj, C, NumFiles, FromJSON);
      if (!O)
        return O.takeError();
      if (uint64_t(O->Ordinal) + Count.value_or(1) > MaxRunOrdinal)
        return makeSawButExpectedError(
            *Obj,
            "an ordinal and a count of obligations whose ordinals are less "
            "than %u",
            MaxRunOrdinal);
      for (unsigned I = 0; I < Count.value_or(1); ++I) {
        Out.push_back(*O);
        Out.back().Ordinal = O->Ordinal + I;
      }
    }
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
static llvm::Expected<CallArgument>
readArgument(const llvm::json::Value &V, unsigned Position,
             JSONFormat::EntityIdFromJSONFn FromJSON) {
  const Object *Obj = V.getAsObject();
  if (!Obj)
    return makeSawButExpectedError(V, "an object");
  CallArgument A{Position};
  if (const llvm::json::Value *Param = Obj->get(keys::Param)) {
    std::optional<int64_t> Int = Param->getAsInteger();
    if (Position == ImplicitObjectParam || !Int || *Int < 0 ||
        *Int >= ImplicitObjectParam || *Int == Position)
      return makeSawButExpectedError(
          *Param, "a parameter index other than the position of the argument "
                  "at key 'p', in an argument at key 'a'");
    A.Param = static_cast<unsigned>(*Int);
  }
  if (llvm::Error Err = readMechanism(
          *Obj, keys::Lifetime,
          {Mechanism::LifetimeSafety, Mechanism::StaticStorage}, A.Lifetime))
    return std::move(Err);
  if (llvm::Error Err = readConditional(*Obj, A.Lifetime != Mechanism::None,
                                        keys::Lifetime, A))
    return std::move(Err);
  if (llvm::Error Err = readMechanism(*Obj, keys::Escape,
                                      {Mechanism::StaticStorage}, A.Escape))
    return std::move(Err);
  if (llvm::Error Err =
          readMechanism(*Obj, keys::Into, {Mechanism::OwnStorage}, A.Into))
    return std::move(Err);
  if (llvm::Error Err = readOptionalParam(*Obj, keys::Forwards, A.Forwards))
    return std::move(Err);
  if (const llvm::json::Value *Opaque = Obj->get(keys::Opaque)) {
    if (Opaque->getAsBoolean() != true || !A.Forwards)
      return makeSawButExpectedError(*Opaque,
                                     "true at key 'op', with a key 'fw'");
    A.ForwardsOpaque = true;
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
  // A call records only the arguments it knows something about.
  if (A.Lifetime == Mechanism::None && A.Conditional.empty() &&
      A.Escape == Mechanism::None && A.Into == Mechanism::None && !A.Forwards &&
      !A.IfUnknown)
    return makeSawButExpectedError(
        V, "an argument with a key 'lt', 'if', 'es', 'in', "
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
  if (llvm::Error Err = readLineColumn(*Obj, C.Line, C.Column))
    return std::move(Err);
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
    if (Kind == CallKind::Indirect)
      return makeSawButExpectedError(*Callee, "no key 'f' in an indirect call");
    const Object *CalleeObj = Callee->getAsObject();
    if (!CalleeObj)
      return makeSawButExpectedError(*Callee, "an entity id at key 'f'");
    llvm::Expected<EntityId> Id = FromJSON(*CalleeObj);
    if (!Id)
      return Id.takeError();
    C.Callee = *Id;
  } else if (Kind != CallKind::Indirect) {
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
  if (const llvm::json::Value *NonNull = Obj->get(keys::NonNullResult)) {
    const Object *IdObj = NonNull->getAsObject();
    if (!IdObj || !C.Callee)
      return makeSawButExpectedError(
          *NonNull, "an entity id at key 'nn', in a call with a callee");
    llvm::Expected<EntityId> Id = FromJSON(*IdObj);
    if (!Id)
      return Id.takeError();
    C.NonNullResult = *Id;
  }

  return C;
}

/// Reads the tally of a metric-only summary at the keys "tl" and "tlx" of
/// \p Data, if it has them (see serializeTally), into \p Out, sorted by key.
static llvm::Error readTally(const Object &Data,
                             JSONFormat::EntityIdFromJSONFn FromJSON,
                             std::vector<ObligationTally> &Out) {
  if (const llvm::json::Value *V = Data.get(keys::Tally)) {
    const Object *Rows = V->getAsObject();
    if (!Rows)
      return makeSawButExpectedError(*V, "an object at key 'tl'");
    for (const auto &[Name, RowValue] : *Rows) {
      std::optional<ObligationCategory> C = categoryFromString(Name);
      const Object *Row = RowValue.getAsObject();
      if (!C || !Row || Row->empty())
        return makeSawButExpectedError(
            RowValue,
            "a non-empty object of counts by outcome, at the key of an "
            "obligation category, not '%s'",
            Name.str().c_str());
      for (const auto &[OutcomeKey, CountValue] : *Row) {
        llvm::StringRef Outcome = OutcomeKey;
        std::optional<Mechanism> M =
            Outcome == UnsafeOutcome ? std::optional<Mechanism>(Mechanism::None)
                                     : mechanismFromString(Outcome);
        // What a conditional mechanism, an annotation or an export decides
        // has more than an outcome: it is in "tlx".
        if (!M || (*M == Mechanism::None && Outcome != UnsafeOutcome) ||
            isConditional(*M) || trustsAnnotation(*M) ||
            *M == Mechanism::Exported)
          return makeSawButExpectedError(
              *Row,
              "'%s' or a mechanism that decides alone as an outcome, not '%s'",
              UnsafeOutcome.str().c_str(), Outcome.str().c_str());
        llvm::Expected<uint64_t> N = readCount(CountValue);
        if (!N)
          return N.takeError();
        Out.push_back({*C, *M, {}, std::nullopt, std::nullopt, *N});
      }
    }
  }
  if (const llvm::json::Value *V = Data.get(keys::TallyOthers)) {
    const Array *List = V->getAsArray();
    if (!List || List->empty())
      return makeSawButExpectedError(*V, "a non-empty array at key 'tlx'");
    for (const llvm::json::Value &Item : *List) {
      const Object *Obj = Item.getAsObject();
      const llvm::json::Value *Category =
          Obj ? Obj->get(keys::Category) : nullptr;
      std::optional<ObligationCategory> C =
          Category ? readCategory(*Category) : std::nullopt;
      if (!C)
        return makeSawButExpectedError(Item, "an object with a category at "
                                             "key 'k'");
      ObligationTally T{*C};
      if (const llvm::json::Value *By = Obj->get("by")) {
        std::optional<llvm::StringRef> Name = By->getAsString();
        std::optional<Mechanism> M =
            Name ? mechanismFromString(*Name) : std::nullopt;
        if (!M || isConditional(*M) || *M == Mechanism::None ||
            *M == Mechanism::Exported)
          return makeSawButExpectedError(*By, "a mechanism");
        T.By = *M;
      }
      if (llvm::Error Err = readOptionalParam(*Obj, keys::Param, T.Param))
        return Err;
      // Only an escape of a parameter declared `noescape` stays tallied
      // when exported.
      if (T.Param) {
        if (T.By != Mechanism::None || T.Category != ObligationCategory::Escape)
          return makeSawButExpectedError(
              Item, "a key 'p' only in an escape obligation without 'by'");
        T.By = Mechanism::Exported;
      }
      struct Reader {
        std::vector<ConditionalVerdict> &Out;
        void addConditional(Mechanism M) { Out.push_back({M}); }
      } R{T.Conditional};
      if (llvm::Error Err =
              readConditional(*Obj, T.By != Mechanism::None, "by", R))
        return Err;
      if (llvm::Error Err =
              readTrusts(*Obj, T.Category, T.By, FromJSON, T.Trusts))
        return Err;
      T.Count = 1;
      if (const llvm::json::Value *Count = Obj->get(keys::Count)) {
        llvm::Expected<uint64_t> N = readCount(*Count);
        if (!N)
          return N.takeError();
        T.Count = *N;
      }
      Out.push_back(std::move(T));
    }
  }
  llvm::sort(Out, [](const ObligationTally &L, const ObligationTally &R) {
    return L.key() < R.key();
  });
  for (size_t I = 1; I < Out.size(); ++I)
    if (Out[I - 1].key() == Out[I].key())
      return makeSawButExpectedError(
          Data, "a tally that counts each kind of obligation once");
  return llvm::Error::success();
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

  const Array *Files = Data.getArray(keys::Files);
  if (!Files)
    return makeSawButExpectedError(Data, "an array at key 'fs'");
  for (const llvm::json::Value &F : *Files) {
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

  // A metric-only summary may omit them.
  if (const llvm::json::Value *Obligations = Data.get(keys::Obligations)) {
    if (!Obligations->getAsArray())
      return makeSawButExpectedError(Data, "an array at key 'o'");
    if (llvm::Error Err = readObligations(*Obligations, Summary->Files.size(),
                                          FromJSON, Summary->Obligations))
      return std::move(Err);
  }
  if (llvm::Error Err = readTally(Data, FromJSON, Summary->Tally))
    return std::move(Err);
  if (const llvm::json::Value *GroupValue = Data.get(keys::Group)) {
    const Object *IdObj = GroupValue->getAsObject();
    if (!IdObj)
      return makeSawButExpectedError(*GroupValue, "an entity id at key 'g'");
    llvm::Expected<EntityId> Id = FromJSON(*IdObj);
    if (!Id)
      return Id.takeError();
    Summary->Group = *Id;
  }

  if (const llvm::json::Value *CountsValue = Data.get(keys::ExportCounts)) {
    const Array *Rows = CountsValue->getAsArray();
    if (!Rows)
      return makeSawButExpectedError(*CountsValue, "an array at key 'ec'");
    for (const llvm::json::Value &V : *Rows) {
      const Object *Obj = V.getAsObject();
      if (!Obj || (Obj->get(keys::Param) != nullptr) ==
                      (Obj->get(keys::Params) != nullptr))
        return makeSawButExpectedError(
            V, "a row of export counts with a key 'p' or 'ps'");
      llvm::Expected<ExportCounts> Row =
          readCounts(V, {keys::Param, keys::Params});
      if (!Row)
        return Row.takeError();
      if (Row->empty())
        return makeSawButExpectedError(V,
                                       "a row of export counts with a count");
      bool Inserted;
      if (Obj->get(keys::Param)) {
        std::optional<unsigned> Param;
        if (llvm::Error Err = readOptionalParam(*Obj, keys::Param, Param))
          return std::move(Err);
        Inserted = Summary->ExportedFor.try_emplace(*Param, *Row).second;
      } else {
        std::vector<unsigned> Params;
        if (llvm::Error Err = readParams(*Obj, keys::Params, Params))
          return std::move(Err);
        Inserted = Summary->ExportedForSeveral.try_emplace(Params, *Row).second;
      }
      if (!Inserted)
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
      std::optional<llvm::StringRef> Name =
          Obj ? Obj->getString("name") : std::nullopt;
      if (!DeclObj || !Name || Name->empty())
        return makeSawButExpectedError(
            V, "an object with an entity id at key 'decl' and a non-empty "
               "string at key 'name'");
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
    if (llvm::Error Err = readLineColumn(*Def, D.Line, D.Column))
      return std::move(Err);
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
    if (const llvm::json::Value *Detail = Obj->get("detail")) {
      if (Detail->getAsString() != "metric")
        return makeSawButExpectedError(*Detail, "'metric' at key 'detail'");
      Summary->TranslationUnit->MetricOnly = true;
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
//    "counts": [{"null": 2, "lifetime-opaque": 1}],
//    "owners": [[<entity id>], [<entity id>, <entity id>]],
//    "entities": [{"id": <entity id>, "fi": 0, "internal": true},
//                 {"id": <entity id>, "name": "ext"}],
//    "charges": [
//      {"k": "null", "fi": 0, "l": 3, "c": 5, "by": "known-non-null",
//       "owners": 0},
//      {"origin": "call", "fi": 0, "l": 4, "c": 3, "n": 1,
//       "f": <entity id>, "p": 0, "counts": 0, "lt": "lifetime-safety",
//       "if": {...}, "es": "static-storage", "fw": 1,
//       "override": <entity id>, "owners": 1},
//      {"origin": "body-fallback", "fi": 0, "l": 1, "c": 5,
//       "f": <entity id>, "p": 0, "counts": 0},
//      {"origin": "indirect-call", "fi": 0, "l": 6, "c": 3, "owners": 2}]}
//
// A charge is located as an obligation (its file always written), with its
// expansion and ordinal when they are not 0, and "origin" omitted for
// "body". A body charge has its category, and "by", "if" and "trusts" as an
// obligation (the class it trusts one of "entities" with "owner_invariant", the
// declaration one with "trusted_at"). The other charges but indirect calls have
// the index of their row of "counts", which maps the name of each slot of
// ExportCounts to its count, omitted when 0: a number, or a string of decimal
// digits above 2^53, which JSON numbers do not represent exactly everywhere. A
// call has what its argument knows as an argument of a summary does (its escape
// may also be "unchecked-annotation", for a callee that is not known, with the
// declaration trusted as "trusts"), and, for a virtual call charged one
// method of the family, that method as "override" (one of "entities"). The
// charges in
// code have the index of the set of their owners in "owners". "entities"
// names the entities with a summary
// that the charges refer to, sorted by id (file and "internal" omitted when
// unknown and false; the file is that of the definition of a function or
// class, none without one; no "name", which reports decode from the USR of
// the entity, but for a declaration trusted unchecked that is not a
// contributor; an owner class that charges trust has where it is
// defined as "owner_invariant", and a declaration they trust unchecked where
// it is declared as "trusted_at", located as declarations, with
// "trusted_holder": true if it holds the pointer to a function or block
// called; such a declaration has no summary of its own, the summaries
// trusting it name it). "system_roots"
// lists the distinct sets of system roots of the translation units, each as
// {"roots": [...], "translation_units": 2} with the roots as a translation
// unit records them, sorted by roots (omitted when none). "annotations"
// (UnsafetyScoreResult::Annotations, omitted when none) lists each as a
// definition of a summary does, with the function it annotates (one of
// "entities") as "function", located where the function is defined, sorted
// by function, kind and parameter. Old
// results without "owners", "entities", "system_roots" or
// "annotations" are read as having none. Keys with their default value are
// omitted. The rows and the sets of owners are sorted and
// unique, and the charges sorted by key and unique.
//
// The result of metric-only summaries has "detail": "metric"; its charges
// have their file (and ordinal) but no line and column, a body charge its
// count ("cnt", omitted when 1), and the charges in code the entity of
// their code ("g", ChargedObligation::Group).

/// Writes the location \p L of a charge; by file and ordinal only if
/// \p MetricOnly.
static void serializeLocation(Object &Obj, const ChargeLocation &L,
                              bool MetricOnly) {
  Obj[keys::File] = L.File;
  if (MetricOnly) {
    serializeLineColumn(Obj, L.Line, L.Column);
  } else {
    Obj[keys::Line] = L.Line;
    Obj[keys::Column] = L.Column;
  }
  serializeExpansion(Obj, L.Expansion);
  if (L.Ordinal)
    Obj[keys::Ordinal] = L.Ordinal;
}

static Object serializeResult(const UnsafetyScoreResult &R,
                              JSONFormat::EntityIdToJSONFn ToJSON) {
  Array Files;
  for (const std::string &F : R.Files)
    Files.push_back(F);
  Array Counts;
  for (const ExportCounts &Row : R.Counts) {
    Object Obj;
    for (unsigned I = 0; I < ExportCounts::NumSlots; ++I) {
      auto S = static_cast<ExportCounts::Slot>(I);
      if (Row[S])
        Obj[ExportCounts::getName(S)] = serializeCount(Row[S]);
    }
    Counts.push_back(std::move(Obj));
  }
  Array Charges;
  for (const ChargedObligation &C : R.Charges) {
    Object Obj;
    if (C.Origin != ChargeOrigin::Body)
      Obj["origin"] = toString(C.Origin);
    serializeLocation(Obj, C.At, R.MetricOnly);
    switch (C.Origin) {
    case ChargeOrigin::Body:
      Obj[keys::Category] = toString(C.Category);
      if (C.By != Mechanism::None)
        Obj["by"] = toString(C.By);
      serializeConditional(Obj, C.Conditional);
      if (C.Trusts)
        Obj["trusts"] = ToJSON(*C.Trusts);
      if (C.Count != 1)
        Obj[keys::Count] = serializeCount(C.Count);
      break;
    case ChargeOrigin::Call:
      if (C.LifetimeBy != Mechanism::None)
        Obj[keys::Lifetime] = toString(C.LifetimeBy);
      serializeConditional(Obj, C.Conditional);
      if (C.EscapeBy != Mechanism::None)
        Obj[keys::Escape] = toString(C.EscapeBy);
      if (C.Trusts)
        Obj["trusts"] = ToJSON(*C.Trusts);
      if (C.IntoBy != Mechanism::None)
        Obj[keys::Into] = toString(C.IntoBy);
      if (C.Forwards)
        Obj[keys::Forwards] = *C.Forwards;
      if (C.Override)
        Obj["override"] = ToJSON(*C.Override);
      [[fallthrough]];
    case ChargeOrigin::BodyFallback:
    case ChargeOrigin::ApiFallback:
      if (C.Param)
        Obj[keys::Param] = *C.Param;
      Obj["counts"] = C.Counts;
      break;
    case ChargeOrigin::IndirectCall:
      break;
    }
    if (C.Callee)
      Obj[keys::Callee] = ToJSON(*C.Callee);
    if (C.Owners)
      Obj["owners"] = *C.Owners;
    if (C.Group)
      Obj[keys::Group] = ToJSON(*C.Group);
    Charges.push_back(std::move(Obj));
  }
  Array Owners;
  for (const std::vector<EntityId> &Set : R.Owners) {
    Array Ids;
    for (EntityId Id : Set)
      Ids.push_back(ToJSON(Id));
    Owners.push_back(std::move(Ids));
  }
  Array Entities;
  for (const ChargedEntity &E : R.Entities) {
    Object Obj{{"id", ToJSON(E.Id)}};
    if (!E.Name.empty())
      Obj["name"] = E.Name;
    if (E.File)
      Obj[keys::File] = *E.File;
    if (E.Internal)
      Obj["internal"] = true;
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
    Entities.push_back(std::move(Obj));
  }
  Object Result{{"files", std::move(Files)},
                {"counts", std::move(Counts)},
                {"owners", std::move(Owners)},
                {"entities", std::move(Entities)},
                {"charges", std::move(Charges)}};
  if (!R.SystemRoots.empty()) {
    Array Sets;
    for (const SystemRootSet &S : R.SystemRoots)
      Sets.push_back(Object{{"roots", serializeRoots(S.Roots)},
                            {"translation_units", S.TranslationUnits}});
    Result["system_roots"] = std::move(Sets);
  }
  Array Annotations;
  for (const AnnotationRecord &A : R.Annotations) {
    Object Obj = serializeAnnotation(A.Annotation);
    Obj["function"] = ToJSON(A.Function);
    serializeLocation(Obj, A.At);
    Annotations.push_back(std::move(Obj));
  }
  if (!Annotations.empty())
    Result["annotations"] = std::move(Annotations);
  if (R.MetricOnly)
    Result["detail"] = "metric";
  return Result;
}

/// Reads the location of a charge, written by serializeLocation.
static llvm::Error readLocation(const Object &Obj, size_t NumFiles,
                                ChargeLocation &At) {
  llvm::Expected<unsigned> File = readUnsigned(Obj, keys::File);
  if (!File)
    return File.takeError();
  At.File = *File;
  if (llvm::Error Err = readLineColumn(Obj, At.Line, At.Column))
    return Err;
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
      "origin",        keys::File,    keys::Line,  keys::Column,
      keys::Expansion, keys::Ordinal, keys::Callee};
  switch (C.Origin) {
  case ChargeOrigin::Body: {
    Allowed.append({keys::Category, "by", "if", "trusts", "owners", keys::Count,
                    keys::Group});
    if (const llvm::json::Value *Count = Obj->get(keys::Count)) {
      llvm::Expected<uint64_t> N = readCount(*Count);
      if (!N)
        return N.takeError();
      C.Count = *N;
    }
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
    struct Reader {
      std::vector<ConditionalVerdict> &Out;
      void addConditional(Mechanism M) { Out.push_back({M}); }
    } R{C.Conditional};
    if (llvm::Error Err =
            readConditional(*Obj, C.By != Mechanism::None, "by", R))
      return std::move(Err);
    if (llvm::Error Err =
            readTrusts(*Obj, C.Category, C.By, FromJSON, C.Trusts))
      return std::move(Err);
    break;
  }
  case ChargeOrigin::Call: {
    Allowed.append({keys::Lifetime, "if", keys::Escape, "trusts", keys::Into,
                    keys::Forwards, "override", "owners", keys::Group});
    CallArgument A{0};
    if (llvm::Error Err = readMechanism(
            *Obj, keys::Lifetime,
            {Mechanism::LifetimeSafety, Mechanism::StaticStorage}, A.Lifetime))
      return std::move(Err);
    if (llvm::Error Err = readConditional(*Obj, A.Lifetime != Mechanism::None,
                                          keys::Lifetime, A))
      return std::move(Err);
    if (llvm::Error Err = readMechanism(
            *Obj, keys::Escape,
            {Mechanism::StaticStorage, Mechanism::UncheckedAnnotation},
            A.Escape))
      return std::move(Err);
    if (llvm::Error Err =
            readMechanism(*Obj, keys::Into, {Mechanism::OwnStorage}, A.Into))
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
    C.EscapeBy = A.Escape;
    C.IntoBy = A.Into;
    C.Conditional = std::move(A.Conditional);
    C.Forwards = A.Forwards;
    if (const llvm::json::Value *Override = Obj->get("override")) {
      const Object *IdObj = Override->getAsObject();
      if (!IdObj)
        return makeSawButExpectedError(*Override,
                                       "an entity id at key 'override'");
      llvm::Expected<EntityId> Id = FromJSON(*IdObj);
      if (!Id)
        return Id.takeError();
      C.Override = *Id;
    }
    [[fallthrough]];
  }
  case ChargeOrigin::BodyFallback:
  case ChargeOrigin::ApiFallback: {
    Allowed.append({keys::Param, "counts"});
    if (llvm::Error Err = readOptionalUnsigned(*Obj, keys::Param, C.Param))
      return std::move(Err);
    llvm::Expected<unsigned> Row = readUnsigned(*Obj, "counts");
    if (!Row)
      return Row.takeError();
    if (*Row >= NumRows)
      return makeSawButExpectedError(*Obj->get("counts"),
                                     "a row of counts less than %zu", NumRows);
    C.Counts = *Row;
    break;
  }
  case ChargeOrigin::IndirectCall:
    Allowed.append({"owners", keys::Group});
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
  if (Obj->get(keys::Group)) {
    const Object *Group = Obj->getObject(keys::Group);
    if (!Group)
      return makeSawButExpectedError(*Obj, "an entity id at key 'g'");
    llvm::Expected<EntityId> Id = FromJSON(*Group);
    if (!Id)
      return Id.takeError();
    C.Group = *Id;
  }
  return C;
}

static llvm::Expected<std::unique_ptr<AnalysisResult>>
deserializeResult(const Object &Obj, JSONFormat::EntityIdFromJSONFn FromJSON) {
  auto Result = std::make_unique<UnsafetyScoreResult>();
  const Array *Files = Obj.getArray("files");
  if (!Files)
    return makeSawButExpectedError(Obj, "an array at key 'files'");
  for (const llvm::json::Value &F : *Files) {
    std::optional<llvm::StringRef> Path = F.getAsString();
    if (!Path)
      return makeSawButExpectedError(F, "a string");
    if (!Result->Files.empty() && Result->Files.back() >= *Path)
      return makeSawButExpectedError(F, "a file after '%s'",
                                     Result->Files.back().c_str());
    Result->Files.push_back(Path->str());
  }
  const Array *Counts = Obj.getArray("counts");
  if (!Counts)
    return makeSawButExpectedError(Obj, "an array at key 'counts'");
  for (const llvm::json::Value &V : *Counts) {
    llvm::Expected<ExportCounts> Row = readCounts(V);
    if (!Row)
      return Row.takeError();
    if (!Result->Counts.empty() && !(Result->Counts.back() < *Row))
      return makeSawButExpectedError(V, "rows of counts sorted and unique");
    Result->Counts.push_back(*Row);
  }
  const Array NoOwners;
  const Array *Owners = Obj.getArray("owners");
  if (!Owners && Obj.get("owners"))
    return makeSawButExpectedError(Obj, "an array at key 'owners'");
  for (const llvm::json::Value &V : Owners ? *Owners : NoOwners) {
    const Array *Ids = V.getAsArray();
    if (!Ids || Ids->empty())
      return makeSawButExpectedError(V, "a non-empty array of entity ids");
    std::vector<EntityId> Set;
    for (const llvm::json::Value &IdValue : *Ids) {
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
  }
  const Array *Entities = Obj.getArray("entities");
  if (!Entities && Obj.get("entities"))
    return makeSawButExpectedError(Obj, "an array at key 'entities'");
  for (const llvm::json::Value &V : Entities ? *Entities : NoOwners) {
    const Object *E = V.getAsObject();
    const Object *IdObj = E ? E->getObject("id") : nullptr;
    if (!IdObj)
      return makeSawButExpectedError(V, "an entity with an 'id'");
    std::string Name;
    if (const llvm::json::Value *NameValue = E->get("name")) {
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
      return std::move(Err);
    if (Entity.File && *Entity.File >= Result->Files.size())
      return makeSawButExpectedError(*E->get(keys::File),
                                     "a file index less than %zu",
                                     Result->Files.size());
    for (auto [Key, Field] :
         {std::pair{"internal", &Entity.Internal},
          std::pair{"trusted_holder", &Entity.TrustedHolder}}) {
      const llvm::json::Value *Flag = E->get(Key);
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
      const llvm::json::Value *At = E->get(Key);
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
    if (!Result->Entities.empty() && !(Result->Entities.back().Id < Entity.Id))
      return makeSawButExpectedError(V, "entities sorted by id and unique");
    Result->Entities.push_back(std::move(Entity));
  }
  const Array *Charges = Obj.getArray("charges");
  if (!Charges)
    return makeSawButExpectedError(Obj, "an array at key 'charges'");
  for (const llvm::json::Value &V : *Charges) {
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
    if (C->Override && !Result->getEntity(*C->Override))
      return makeSawButExpectedError(
          V, "a charge whose 'override' is one of 'entities'");
    if (!Result->Charges.empty() && !(Result->Charges.back().key() < C->key()))
      return makeSawButExpectedError(V, "charges sorted by key and unique");
    Result->Charges.push_back(std::move(*C));
  }
  if (const llvm::json::Value *V = Obj.get("system_roots")) {
    const Array *Sets = V->getAsArray();
    if (!Sets)
      return makeSawButExpectedError(*V, "an array at key 'system_roots'");
    for (const llvm::json::Value &SetValue : *Sets) {
      const Object *Set = SetValue.getAsObject();
      const llvm::json::Value *Roots = Set ? Set->get("roots") : nullptr;
      std::optional<uint64_t> Count =
          Set ? Set->getInteger("translation_units") : std::nullopt;
      if (!Roots || !Count || !*Count ||
          *Count > std::numeric_limits<unsigned>::max())
        return makeSawButExpectedError(
            SetValue, "an object with 'roots' and 'translation_units'");
      SystemRootSet S;
      S.TranslationUnits = static_cast<unsigned>(*Count);
      if (llvm::Error Err = readRoots(*Roots, S.Roots))
        return std::move(Err);
      if (!Result->SystemRoots.empty() &&
          !(Result->SystemRoots.back().Roots < S.Roots))
        return makeSawButExpectedError(
            SetValue, "sets of system roots sorted and unique");
      Result->SystemRoots.push_back(std::move(S));
    }
  }
  if (const llvm::json::Value *V = Obj.get("annotations")) {
    const Array *Annotations = V->getAsArray();
    if (!Annotations)
      return makeSawButExpectedError(*V, "an array at key 'annotations'");
    for (const llvm::json::Value &AV : *Annotations) {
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
    }
  }
  if (const llvm::json::Value *Detail = Obj.get("detail")) {
    if (Detail->getAsString() != "metric")
      return makeSawButExpectedError(*Detail, "'metric' at key 'detail'");
    Result->MetricOnly = true;
  }
  return std::move(Result);
}

static JSONFormat::AnalysisResultRegistry::Add<UnsafetyScoreResult>
    RegisterResult(serializeResult, deserializeResult);

namespace clang::ssaf {
// NOLINTNEXTLINE(misc-use-internal-linkage)
volatile int UnsafetyScoreJSONFormatAnchorSource = 0;
} // namespace clang::ssaf
