//===- UnsafetyScoreFormat.cpp --------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// JSON serialization of UnsafetyScoreEntitySummary, and of the whole-program
// results of UnsafetyScoreAnalysis.h (see below):
//
//   {"files": [<entity id>, <entity id>],
//    "obligations": [{"category": "null", "line": 3, "column": 5,
//                     "ordinal": 1, "by": "known-non-null"},
//                    {"category": "null", "file": 1, "line": 4, "column": 9,
//                     "by": "declared-non-null",
//                     "assumes": [<entity id>]},
//                    {"line": 6, "column": 7, "count": 3,
//                     "by": "exported", "export": "opaque", "param": 0},
//                    {"categories": ["lifetime", "escape"], "line": 8,
//                     "column": 3, "by": "exported", "param": "this"}],
//    "calls": [{"callee": <entity id>, "line": 4, "column": 3,
//               "ordinal": 1, "contract": 0,
//               "args": [{"lifetime": "lifetime-safety",
//                         "escape": "static-storage",
//                         "into": "own-storage", "forwards": 1},
//                        {"param": 3, "forwards": "this"}],
//               "this": {"lifetime": "static-storage"}},
//              {"kind": "virtual", "callee": <entity id>, "line": 9,
//               "column": 5, "if_unresolved": [{"line": 9, "column": 3,
//                                               "count": 2}]}],
//    "address_taken": [<entity id>],
//    "views": [{"decl": <entity id>, "shape": "(;*!)", "line": 1,
//               "column": 5}],
//    "open_non_null": [{"line": 2, "column": 15}],
//    "owner_invariant": {"line": 1, "column": 21},
//    "trusted_declarations": [{"decl": <entity id>, "name": "ext", "line": 2,
//                              "column": 6}],
//    "definition": {"line": 1, "column": 5, "visibility": "external",
//                   "virtual": true, "trusted_params": [0],
//                   "annotations": [{"kind": "noescape", "param": 0,
//                                    "line": 1, "column": 12,
//                                    "check": "checked"}]},
//    "name": "WebCore::Node::ref", "name_file": 0, "internal": true}
//
// and the summary of the marker entity of a translation unit
// (TranslationUnitMarkerUSR) has nothing but
//
//   {"files": [], "obligations": [],
//    "translation_unit": {"system_roots": [
//      {"path": "/path/sdk", "kind": "sysroot",
//       "identity": "macosx27.0 27.0"},
//      {"path": "/path/sdk2", "kind": "sysroot", "unexpected": true}],
//      "views": [{"decl": <entity id>, "shape": "(;*)"}]}}
//
// its system roots (TranslationUnitFacts) sorted by path and unique, each
// with its kind ("sysroot", "builtin", "toolchain-libcxx", "driver",
// "given"); "identity" is omitted when empty, "unexpected" when false; and
// the views of its contributors (TranslationUnitFacts::Views, required, so
// that summaries of older versions are rejected), never located, in any
// order (linking rewrites their entity ids in place).
//
// The summary of the entity of a file (FileEntityUSRPrefix) has nothing but
//
//   {"path": "/path/a.cpp"}
//
// and "files" of the other summaries lists the entities of the files they
// refer to, unique, so that each path is written once for a translation
// unit (and for a link unit, whose linker merges the entities of a file;
// their paths must be the same). A summary still has its own list, as the
// summaries of an entity that several translation units have are merged
// by the linker without the marker of their translation units.
//
// A parameter ("param", "params", "forwards", "trusted_params") is its
// index, or "this" for the implicit object (ImplicitObjectParam). (The
// whole-program result below still writes ImplicitObjectParam as
// 4294967295, and an annotation's "param" is always an index.)
//
// An entry of "obligations" is a run of obligations: those of each of its
// categories at its location whose ordinals are "ordinal" (omitted when
// zero) up to "ordinal" + "count" - 1 ("count" omitted when 1, and the
// ordinals less than UnresolvedOrdinalBase, which bounds the count), and
// that are otherwise the same. Its categories are "category", or
// "categories" (at least two, in the order of ObligationCategory), or, if it
// has neither, lifetime, bounds and escape: those of each level of
// indirection of an argument of a callee that is not known, the levels of
// indirection of one argument being consecutive ordinals at one location.
// The writer joins what it can (in any order of the obligations), and the
// reader expands the runs into obligations sorted by key, so a summary does
// not depend on the order in which its obligations were found. Runs may
// overlap: the obligations they give are kept as given, even with the same
// key (the writer keeps duplicate obligations, which the extractor never
// makes, as separate runs, as the summary has them).
//
// "by" is omitted when nothing decided the
// verdict, i.e. the obligation is unsafe. An exported obligation has
// "by": "exported", how it is exported as "export" unless it is "argument",
// and the parameter it depends on, if any, as "param", or else, for an
// opaque export, the parameters it depends on as "params" (sorted). A Null
// obligation decided by what declarations say lists them as "assumes"
// (Obligation::Assumes): required with "declared-non-null", allowed with
// "known-non-null", "flow-nullability" and "sanitizer". A Null or Lifetime
// obligation decided by "owner-invariant" names the owner class it trusts
// as "trusts" (Obligation::Trusts), and a Null or Escape obligation decided
// by "unchecked-annotation" the declaration it trusts; a Lifetime obligation
// decided by "lifetimebound" the callee whose `lifetimebound` annotations it
// trusts, as does an argument export that relies on them; nothing else has
// it.
//
// Everything is located by "file", the index of a file in "files" (omitted
// when 0), "line" and "column". A call is located as an obligation is. (An
// array, "at": [file, line, column], was measured to be larger as the
// summaries are pretty-printed, one element per line.) Its "kind" is
// omitted when "direct". Its "contract" is the ordinal of the Bounds
// obligation at the same location that charges it. Its "if_unresolved"
// lists, as "obligations" does, those charged if the link unit defines no
// function it may reach (CallSite::IfUnresolved), their ordinals written
// relative to UnresolvedOrdinalBase; never in an indirect call.
//
// What conditional mechanisms would decide, if they are in force, is listed
// (when "by" is omitted and there is any) as
//
//   "if": {"webkit-checked": "trapped", "webkit-ref-counted": "suppressed"}
//
// mapping each mechanism to the verdict it decides, or to "suppressed" when
// the developer suppressed the warning it would give about the operation.
// An argument lists them likewise when "lifetime" is omitted.
//
// An obligation, a call or a definition in a macro has its expansion key
// (Obligation::Expansion) as "expansion", 16 hexadecimal digits (a string:
// JSON numbers above 2^53 are not exact everywhere). "visibility" is omitted
// when "discardable" (the most frequent: inline functions and template
// instantiations), "virtual" when false, "trusted_params" when empty,
// "definition" for a contributor
// that is not a function with a body. "annotations" (FunctionDefinition::
// Annotations), omitted when empty, are sorted by kind and parameter, each
// located where the parameter is declared, with how the warning checking it
// fared ("checked", "not-analyzed", "disabled", "fired", "violated"); their
// kind is "noescape" or "lifetimebound" (whose "param" is 4294967295 for the
// implicit object parameter).
//
// "name" is omitted when empty, "name_file" when unknown and "internal" when
// false.
//
// Linking merges the copies of an entity without knowing the paths of the
// files (see mergeSummaries): where copies are named, defined, declare an
// annotated parameter or define an owner class in different files, the
// merged summary keeps the others as candidates, "name_files_elsewhere"
// (file indices, increasing, not "name_file") and "elsewhere" in
// "definition", in an annotation and in "owner_invariant" (locations, one
// per file, sorted by file, none in the file of the location they are with;
// omitted when none, which is all but always). The whole-program step takes
// the first by path, line, column and expansion.
//
// "calls", "address_taken", "views" and "open_non_null" are omitted when
// empty; so are, in a call,
// "callee" for an indirect call (which has no "args" or "this" either),
// "contract" and "args", and in an argument every key that has its default
// value. A call only records the arguments it knows something about, so an
// argument has at least one of "lifetime", "if", "escape", "into" and
// "forwards". The arguments of a call are sorted by parameter: "args" has those
// of explicit parameters, each with its "param" unless it is its position
// in "args" (and the reader rejects a "param" that is), and "this" that of
// the implicit object, without "param". A view
// (NullabilityView) has a non-empty shape; a contributor only records those
// located (as an obligation is) where they declare something non-null, the
// others being its translation unit's. So is a declaration open to code
// outside the link unit located. "owner_invariant", omitted for a contributor
// that is not an owner class (UnsafetyScoreEntitySummary::OwnerInvariant), is
// where the class is defined. "trusted_declarations" (TrustedDeclarations,
// omitted when empty, in any order, sorted when read) lists each declaration
// obligations trust unchecked as "decl", with its "name", "internal" and
// "holder" (omitted when false) and where the contributor sees it, located
// as an obligation is. Entity ids are written as the JSON format writes
// them, so the linker can rewrite them.
//
//===----------------------------------------------------------------------===//

#include "SSAFAnalysesCommon.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScoreAnalysis.h"
#include "clang/ScalableStaticAnalysis/Core/EntityLinker/EntitySummaryMerger.h"
#include "clang/ScalableStaticAnalysis/Core/Serialization/JSONFormat.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/JSON.h"
#include <cassert>
#include <limits>
#include <map>
#include <tuple>

using namespace clang;
using namespace ssaf;
using Array = llvm::json::Array;
using Object = llvm::json::Object;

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
    Obj["expansion"] = llvm::utohexstr(Expansion, /*LowerCase=*/true,
                                       /*Width=*/16);
}

/// Writes the index \p File of a file of a summary, unless it is the first.
static void serializeFile(Object &Obj, unsigned File) {
  if (File)
    Obj["file"] = File;
}

static void serializeLocation(Object &Obj, const DeclarationLocation &L) {
  serializeFile(Obj, L.File);
  Obj["line"] = L.Line;
  Obj["column"] = L.Column;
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
  Object Obj{{"kind", toString(A.Kind)}, {"param", A.Param}};
  serializeLocation(Obj, A.At);
  Obj["check"] = toString(A.Check);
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
    Object Obj{{"path", R.Path}, {"kind", toString(R.Kind)}};
    if (!R.Identity.empty())
      Obj["identity"] = R.Identity;
    if (R.Unexpected)
      Obj["unexpected"] = true;
    Result.push_back(std::move(Obj));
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
    if (const llvm::json::Value *I = Obj->get("identity")) {
      std::optional<llvm::StringRef> S = I->getAsString();
      if (!S || S->empty())
        return makeSawButExpectedError(*I, "a non-empty string at key "
                                           "'identity'");
      R.Identity = S->str();
    }
    if (const llvm::json::Value *U = Obj->get("unexpected")) {
      std::optional<bool> B = U->getAsBoolean();
      if (!B)
        return makeSawButExpectedError(*U, "a boolean at key 'unexpected'");
      R.Unexpected = *B;
    }
    Out.push_back(std::move(R));
  }
  return llvm::Error::success();
}

/// The categories of a run of obligations that names none: those of each
/// level of indirection of an argument of a callee that is not known.
static constexpr ObligationCategory DefaultRunCategories[] = {
    ObligationCategory::Lifetime, ObligationCategory::Bounds,
    ObligationCategory::Escape};

static bool sameLocation(const Obligation &A, const Obligation &B) {
  return std::tie(A.File, A.Line, A.Column, A.Expansion) ==
         std::tie(B.File, B.Line, B.Column, B.Expansion);
}

/// \returns whether the obligations \p A and \p B are the same but for their
/// category and ordinal.
static bool sameButKey(const Obligation &A, const Obligation &B) {
  return std::tie(A.File, A.Line, A.Column, A.Expansion, A.By, A.Conditional,
                  A.Export, A.Param, A.Params, A.Assumes, A.Trusts) ==
         std::tie(B.File, B.Line, B.Column, B.Expansion, B.By, B.Conditional,
                  B.Export, B.Param, B.Params, B.Assumes, B.Trusts);
}

/// Writes the run of obligations of \p Categories that are \p First but for
/// their category and ordinal, \p Count of each from the ordinal of
/// \p First, written relative to \p Base.
static Object serializeRun(const Obligation &First,
                           llvm::ArrayRef<ObligationCategory> Categories,
                           unsigned Count, unsigned Base,
                           JSONFormat::EntityIdToJSONFn ToJSON) {
  assert(First.Ordinal >= Base && "an ordinal below the base");
  Object Obj;
  if (Categories.size() == 1) {
    Obj["category"] = toString(Categories.front());
  } else if (!llvm::equal(Categories, DefaultRunCategories)) {
    Array Names;
    for (ObligationCategory C : Categories)
      Names.push_back(toString(C));
    Obj["categories"] = std::move(Names);
  }
  serializeFile(Obj, First.File);
  Obj["line"] = First.Line;
  Obj["column"] = First.Column;
  if (First.Ordinal != Base)
    Obj["ordinal"] = First.Ordinal - Base;
  if (Count != 1)
    Obj["count"] = Count;
  if (First.By != Mechanism::None)
    Obj["by"] = toString(First.By);
  if (First.By == Mechanism::Exported && First.Export != ExportKind::Argument)
    Obj["export"] = toString(First.Export);
  if (First.Param)
    Obj["param"] = serializeParam(*First.Param);
  if (!First.Params.empty())
    Obj["params"] = serializeParams(First.Params);
  serializeConditional(Obj, First.Conditional);
  serializeExpansion(Obj, First.Expansion);
  if (!First.Assumes.empty()) {
    Array Assumes;
    for (EntityId Id : First.Assumes)
      Assumes.push_back(ToJSON(Id));
    Obj["assumes"] = std::move(Assumes);
  }
  if (First.Trusts)
    Obj["trusts"] = ToJSON(*First.Trusts);
  return Obj;
}

/// Writes \p Obligations, whose ordinals are from \p Base on, as runs: the
/// obligations of one category at one location with consecutive ordinals and
/// the same verdict are one run, and the runs of several categories at one
/// location with the same ordinals and verdict are one, as those of the
/// levels of indirection of an argument are. Sorted by location, ordinal
/// and categories; the order of \p Obligations does not matter.
static Array serializeObligations(const std::vector<Obligation> &Obligations,
                                  unsigned Base,
                                  JSONFormat::EntityIdToJSONFn ToJSON) {
  std::vector<const Obligation *> Sorted;
  for (const Obligation &O : Obligations)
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
    Result.push_back(
        serializeRun(*R.First, R.Categories, R.Count, Base, ToJSON));
  return Result;
}

/// Writes what a call knows about its argument \p A but its parameter.
static Object serializeArgument(const CallArgument &A) {
  Object Arg;
  if (A.Lifetime != Mechanism::None)
    Arg["lifetime"] = toString(A.Lifetime);
  serializeConditional(Arg, A.Conditional);
  if (A.Escape != Mechanism::None)
    Arg["escape"] = toString(A.Escape);
  if (A.Into != Mechanism::None)
    Arg["into"] = toString(A.Into);
  if (A.Forwards)
    Arg["forwards"] = serializeParam(*A.Forwards);
  return Arg;
}

static Object serialize(const EntitySummary &S,
                        JSONFormat::EntityIdToJSONFn ToJSON) {
  const auto &Summary = static_cast<const UnsafetyScoreEntitySummary &>(S);
  if (Summary.FilePath)
    return Object{{"path", *Summary.FilePath}};
  Array Files;
  for (EntityId F : Summary.Files)
    Files.push_back(ToJSON(F));
  Object Result{{"files", std::move(Files)},
                {"obligations", serializeObligations(Summary.Obligations,
                                                     /*Base=*/0, ToJSON)}};

  Array Calls;
  for (const CallSite &C : Summary.Calls) {
    Object Obj{{"line", C.Line}, {"column", C.Column}};
    if (C.Kind != CallKind::Direct)
      Obj["kind"] = toString(C.Kind);
    serializeFile(Obj, C.File);
    if (C.Callee)
      Obj["callee"] = ToJSON(*C.Callee);
    if (C.Ordinal)
      Obj["ordinal"] = C.Ordinal;
    if (C.ContractOrdinal)
      Obj["contract"] = *C.ContractOrdinal;
    serializeExpansion(Obj, C.Expansion);
    Array Args;
    for (const CallArgument &A : C.Arguments) {
      Object Arg = serializeArgument(A);
      if (A.Param == ImplicitObjectParam) {
        Obj["this"] = std::move(Arg);
        continue;
      }
      if (A.Param != Args.size())
        Arg["param"] = A.Param;
      Args.push_back(std::move(Arg));
    }
    if (!Args.empty())
      Obj["args"] = std::move(Args);
    if (!C.IfUnresolved.empty())
      Obj["if_unresolved"] =
          serializeObligations(C.IfUnresolved, UnresolvedOrdinalBase, ToJSON);
    Calls.push_back(std::move(Obj));
  }
  if (!Calls.empty())
    Result["calls"] = std::move(Calls);

  Array AddressTaken;
  for (EntityId Id : Summary.AddressTaken)
    AddressTaken.push_back(ToJSON(Id));
  if (!AddressTaken.empty())
    Result["address_taken"] = std::move(AddressTaken);

  Array Views;
  for (const NullabilityView &V : Summary.Views) {
    Object Obj{{"decl", ToJSON(V.Decl)}, {"shape", V.Shape}};
    if (V.At)
      serializeLocation(Obj, *V.At);
    Views.push_back(std::move(Obj));
  }
  if (!Views.empty())
    Result["views"] = std::move(Views);

  Array Open;
  for (const DeclarationLocation &D : Summary.OpenNonNull) {
    Object Obj;
    serializeLocation(Obj, D);
    Open.push_back(std::move(Obj));
  }
  if (!Open.empty())
    Result["open_non_null"] = std::move(Open);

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
    Object Def{{"line", D->Line}, {"column", D->Column}};
    serializeFile(Def, D->File);
    if (D->Vis != FunctionVisibility::Discardable)
      Def["visibility"] = toString(D->Vis);
    serializeExpansion(Def, D->Expansion);
    if (D->Virtual)
      Def["virtual"] = true;
    if (!D->TrustedParams.empty())
      Def["trusted_params"] = serializeParams(D->TrustedParams);
    Array Annotations;
    for (const CheckedAnnotation &A : D->Annotations) {
      Object Obj = serializeAnnotation(A);
      serializeElsewhere(Obj, A.AtElsewhere);
      Annotations.push_back(std::move(Obj));
    }
    if (!Annotations.empty())
      Def["annotations"] = std::move(Annotations);
    serializeElsewhere(Def, D->Elsewhere);
    Result["definition"] = std::move(Def);
  }
  if (!Summary.ReadableName.empty())
    Result["name"] = Summary.ReadableName;
  if (Summary.NameFile)
    Result["name_file"] = *Summary.NameFile;
  if (!Summary.NameFilesElsewhere.empty())
    Result["name_files_elsewhere"] = Array(Summary.NameFilesElsewhere);
  if (Summary.Internal)
    Result["internal"] = true;
  if (const std::optional<TranslationUnitFacts> &TU = Summary.TranslationUnit) {
    Array TUViews;
    for (const NullabilityView &V : TU->Views)
      TUViews.push_back(Object{{"decl", ToJSON(V.Decl)}, {"shape", V.Shape}});
    Result["translation_unit"] =
        Object{{"system_roots", serializeRoots(TU->SystemRoots)},
               {"views", std::move(TUViews)}};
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
  const llvm::json::Value *V = Obj.get("expansion");
  if (!V)
    return llvm::Error::success();
  std::optional<llvm::StringRef> Hex = V->getAsString();
  if (!Hex || Hex->size() != 16 || Hex->getAsInteger(16, Out) || !Out)
    return makeSawButExpectedError(
        *V, "16 hexadecimal digits, not all zero, at key 'expansion'");
  return llvm::Error::success();
}

/// Reads the index of a file at key "file" of \p Obj into \p Out, 0 if there
/// is none, which must be less than \p NumFiles.
static llvm::Error readFile(const Object &Obj, size_t NumFiles, unsigned &Out) {
  std::optional<unsigned> File;
  if (llvm::Error Err = readOptionalUnsigned(Obj, "file", File))
    return Err;
  Out = File.value_or(0);
  if (Out >= NumFiles)
    return File ? makeSawButExpectedError(
                      *Obj.get("file"), "a file index less than %zu", NumFiles)
                : makeSawButExpectedError(
                      Obj, "a location in a summary whose 'files' is not "
                           "empty (no key 'file' is file 0)");
  return llvm::Error::success();
}

/// Reads the location of a declaration from the keys "file", "line",
/// "column" and "expansion" of \p Obj.
static llvm::Expected<DeclarationLocation> readLocation(const Object &Obj,
                                                        size_t NumFiles) {
  DeclarationLocation L;
  for (auto [Field, Key] :
       {std::pair{&L.Line, "line"}, std::pair{&L.Column, "column"}}) {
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

/// Reads the annotation \p V (CheckedAnnotation), located in one of
/// \p NumFiles files.
static llvm::Expected<CheckedAnnotation>
readAnnotation(const llvm::json::Value &V, size_t NumFiles) {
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
  llvm::Expected<unsigned> Param = readUnsigned(*Obj, "param");
  if (!Param)
    return Param.takeError();
  A.Param = *Param;
  llvm::Expected<DeclarationLocation> At = readLocation(*Obj, NumFiles);
  if (!At)
    return At.takeError();
  A.At = *At;
  std::optional<AnnotationCheck> Check;
  if (std::optional<llvm::StringRef> C = Obj->getString("check"))
    Check = annotationCheckFromString(*C);
  if (!Check)
    return makeSawButExpectedError(V, "an annotation 'check'");
  A.Check = *Check;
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
    bool Suppressed = Verdict && *Verdict == toString(Verdict::Suppressed);
    if (!Suppressed && Verdict != toString(getVerdict(*M)))
      return makeSawButExpectedError(
          *Value, "'%s' or '%s'", toString(getVerdict(*M)).str().c_str(),
          toString(Verdict::Suppressed).str().c_str());
    Out.addConditional(*M, Suppressed);
  }
  return llvm::Error::success();
}

/// Reads the array of entity ids at \p Key of \p Obj, if there is one, into
/// \p Out, sorted and unique. \returns whether there was one.
static llvm::Expected<bool>
readEntityIds(const Object &Obj, llvm::StringRef Key,
              JSONFormat::EntityIdFromJSONFn FromJSON,
              std::vector<EntityId> &Out) {
  const llvm::json::Value *V = Obj.get(Key);
  if (!V)
    return false;
  const Array *List = V->getAsArray();
  if (!List)
    return makeSawButExpectedError(*V, "an array at key '%s'",
                                   Key.str().c_str());
  for (const llvm::json::Value &Item : *List) {
    const Object *IdObj = Item.getAsObject();
    if (!IdObj)
      return makeSawButExpectedError(Item, "an entity id");
    llvm::Expected<EntityId> Id = FromJSON(*IdObj);
    if (!Id)
      return Id.takeError();
    Out.push_back(*Id);
  }
  llvm::sort(Out);
  Out.erase(llvm::unique(Out), Out.end());
  return true;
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
/// (and exported as \p Export) trusts, at key "trusts" of \p Obj, into
/// \p Out: what trusting an annotation decides (trustsAnnotation) names what
/// it trusts, and only that: an owner class, Null and Lifetime obligations;
/// an annotation outside the link unit, Null and Escape obligations; the
/// `lifetimebound` annotations of a callee, Lifetime obligations. An
/// Argument export may name the callee whose `lifetimebound` annotations it
/// relies on.
static llvm::Error readTrusts(const Object &Obj, ObligationCategory Category,
                              Mechanism By, ExportKind Export,
                              JSONFormat::EntityIdFromJSONFn FromJSON,
                              std::optional<EntityId> &Out) {
  bool ExportTrusts =
      By == Mechanism::Exported && Export == ExportKind::Argument;
  if (const llvm::json::Value *Trusts = Obj.get("trusts")) {
    const Object *IdObj = Trusts->getAsObject();
    if (!IdObj || !(trustsAnnotation(By) || ExportTrusts))
      return makeSawButExpectedError(
          *Trusts,
          "an entity id at key 'trusts', with 'by' being '%s', '%s' or '%s', "
          "or an argument export",
          toString(Mechanism::OwnerInvariant).str().c_str(),
          toString(Mechanism::UncheckedAnnotation).str().c_str(),
          toString(Mechanism::LifetimeBound).str().c_str());
    llvm::Expected<EntityId> Id = FromJSON(*IdObj);
    if (!Id)
      return Id.takeError();
    Out = *Id;
  }
  if (!trustsAnnotation(By))
    return llvm::Error::success();
  if (By == Mechanism::LifetimeBound) {
    if (!Out || Category != ObligationCategory::Lifetime)
      return makeSawButExpectedError(
          Obj,
          "a lifetime obligation with a key 'trusts', with 'by' being '%s'",
          toString(By).str().c_str());
    return llvm::Error::success();
  }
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
       {std::pair{&O.Line, "line"}, std::pair{&O.Column, "column"}}) {
    llvm::Expected<unsigned> Value = readUnsigned(*Obj, Key);
    if (!Value)
      return Value.takeError();
    *Field = *Value;
  }
  if (llvm::Error Err = readFile(*Obj, NumFiles, O.File))
    return std::move(Err);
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
  if (llvm::Error Err = readOptionalParam(*Obj, "param", O.Param))
    return std::move(Err);
  if (O.Param && O.By != Mechanism::Exported)
    return makeSawButExpectedError(*Obj->get("param"),
                                   "no key 'param' unless 'by' is '%s'",
                                   toString(Mechanism::Exported).str().c_str());
  if (const llvm::json::Value *Export = Obj->get("export")) {
    std::optional<llvm::StringRef> Name = Export->getAsString();
    std::optional<ExportKind> K =
        Name ? exportKindFromString(*Name) : std::nullopt;
    if (!K || O.By != Mechanism::Exported)
      return makeSawButExpectedError(
          *Export, "an export kind, with 'by' being '%s'",
          toString(Mechanism::Exported).str().c_str());
    O.Export = *K;
  }
  // An argument export is about a parameter; a contract is the callers'
  // checking the bounds, whatever the parameters; an into export is about
  // the object.
  if (O.By == Mechanism::Exported &&
      ((O.Export == ExportKind::Argument && !O.Param) ||
       (O.Export == ExportKind::Contract &&
        (O.Param || O.Category != ObligationCategory::Bounds)) ||
       (O.Export == ExportKind::Into &&
        (O.Param != ImplicitObjectParam ||
         O.Category != ObligationCategory::Escape))))
    return makeSawButExpectedError(
        *Obj, "an argument export with a parameter, a bounds contract "
              "export without one, or an escape into export with the "
              "implicit object parameter");
  // An opaque export without a parameter lists the ones it depends on.
  bool HasParams =
      O.By == Mechanism::Exported && O.Export == ExportKind::Opaque && !O.Param;
  if (const llvm::json::Value *Params = Obj->get("params")) {
    if (!HasParams)
      return makeSawButExpectedError(
          *Params, "a non-empty array at key 'params', with an opaque export "
                   "without a key 'param'");
    if (llvm::Error Err = readParams(*Obj, "params", O.Params))
      return std::move(Err);
  } else if (HasParams) {
    return makeSawButExpectedError(
        *Obj, "an opaque export with a key 'param' or 'params'");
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
  // Only what declarations decide about null relies on them; a decided
  // verdict relying on none is not declared-non-null.
  llvm::Expected<bool> HasAssumes =
      readEntityIds(*Obj, "assumes", FromJSON, O.Assumes);
  if (!HasAssumes)
    return HasAssumes.takeError();
  if (*HasAssumes &&
      (O.Category != ObligationCategory::Null || O.Assumes.empty() ||
       !llvm::is_contained({Mechanism::DeclaredNonNull, Mechanism::KnownNonNull,
                            Mechanism::FlowNullability, Mechanism::Sanitizer},
                           O.By)))
    return makeSawButExpectedError(
        *Obj->get("assumes"),
        "a non-empty array at key 'assumes', in a null obligation decided by "
        "'%s', '%s', '%s' or '%s'",
        toString(Mechanism::DeclaredNonNull).str().c_str(),
        toString(Mechanism::KnownNonNull).str().c_str(),
        toString(Mechanism::FlowNullability).str().c_str(),
        toString(Mechanism::Sanitizer).str().c_str());
  if (O.By == Mechanism::DeclaredNonNull && O.Assumes.empty())
    return makeSawButExpectedError(*Obj,
                                   "an obligation with a key 'assumes', "
                                   "with 'by' being '%s'",
                                   toString(O.By).str().c_str());
  if (llvm::Error Err =
          readTrusts(*Obj, O.Category, O.By, O.Export, FromJSON, O.Trusts))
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
/// into \p Out, their ordinals relative to \p Base, sorted by key. The
/// ordinals of a run must be less than \p Base + UnresolvedOrdinalBase: those
/// of the body below the base of those of unresolved calls, which bounds how
/// many obligations a run stands for too.
static llvm::Error readObligations(const llvm::json::Value &V, size_t NumFiles,
                                   JSONFormat::EntityIdFromJSONFn FromJSON,
                                   unsigned Base,
                                   std::vector<Obligation> &Out) {
  const Array *Runs = V.getAsArray();
  if (!Runs)
    return makeSawButExpectedError(V, "an array of obligations");
  for (const llvm::json::Value &RunValue : *Runs) {
    const Object *Obj = RunValue.getAsObject();
    if (!Obj)
      return makeSawButExpectedError(RunValue, "an object");
    llvm::SmallVector<ObligationCategory, 3> Categories;
    const llvm::json::Value *One = Obj->get("category");
    const llvm::json::Value *Several = Obj->get("categories");
    if (One && Several)
      return makeSawButExpectedError(
          *Obj, "an object with a key 'category' or 'categories'");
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
                      "increasing order, at key 'categories'");
    } else {
      Categories.append(std::begin(DefaultRunCategories),
                        std::end(DefaultRunCategories));
    }
    std::optional<unsigned> Count;
    if (llvm::Error Err = readOptionalUnsigned(*Obj, "count", Count))
      return Err;
    if (Count == 0u)
      return makeSawButExpectedError(*Obj->get("count"),
                                     "a positive count at key 'count'");
    for (ObligationCategory C : Categories) {
      llvm::Expected<Obligation> O = readObligation(Obj, C, NumFiles, FromJSON);
      if (!O)
        return O.takeError();
      if (uint64_t(O->Ordinal) + Count.value_or(1) > UnresolvedOrdinalBase)
        return makeSawButExpectedError(
            *Obj,
            "an ordinal (relative to %u) and a count of obligations whose "
            "ordinals are less than %u from it",
            Base, UnresolvedOrdinalBase);
      for (unsigned I = 0; I < Count.value_or(1); ++I) {
        Out.push_back(*O);
        Out.back().Ordinal = Base + O->Ordinal + I;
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
static llvm::Expected<CallArgument> readArgument(const llvm::json::Value &V,
                                                 unsigned Position) {
  const Object *Obj = V.getAsObject();
  if (!Obj)
    return makeSawButExpectedError(V, "an object");
  CallArgument A{Position};
  if (const llvm::json::Value *Param = Obj->get("param")) {
    std::optional<int64_t> Int = Param->getAsInteger();
    if (Position == ImplicitObjectParam || !Int || *Int < 0 ||
        *Int >= ImplicitObjectParam || *Int == Position)
      return makeSawButExpectedError(
          *Param, "a parameter index other than the position of the argument "
                  "at key 'param', in an argument at key 'args'");
    A.Param = static_cast<unsigned>(*Int);
  }
  if (llvm::Error Err = readMechanism(
          *Obj, "lifetime",
          {Mechanism::LifetimeSafety, Mechanism::StaticStorage}, A.Lifetime))
    return std::move(Err);
  if (llvm::Error Err =
          readConditional(*Obj, A.Lifetime != Mechanism::None, "lifetime", A))
    return std::move(Err);
  if (llvm::Error Err =
          readMechanism(*Obj, "escape", {Mechanism::StaticStorage}, A.Escape))
    return std::move(Err);
  if (llvm::Error Err =
          readMechanism(*Obj, "into", {Mechanism::OwnStorage}, A.Into))
    return std::move(Err);
  if (llvm::Error Err = readOptionalParam(*Obj, "forwards", A.Forwards))
    return std::move(Err);
  // A call records only the arguments it knows something about.
  if (A.Lifetime == Mechanism::None && A.Conditional.empty() &&
      A.Escape == Mechanism::None && A.Into == Mechanism::None && !A.Forwards)
    return makeSawButExpectedError(
        V, "an argument with a key 'lifetime', 'if', 'escape', 'into' or "
           "'forwards'");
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
       {std::pair{&C.Line, "line"}, std::pair{&C.Column, "column"}}) {
    llvm::Expected<unsigned> Value = readUnsigned(*Obj, Key);
    if (!Value)
      return Value.takeError();
    *Field = *Value;
  }
  if (llvm::Error Err = readFile(*Obj, Summary.Files.size(), C.File))
    return std::move(Err);
  std::optional<unsigned> Ordinal;
  if (llvm::Error Err = readOptionalUnsigned(*Obj, "ordinal", Ordinal))
    return std::move(Err);
  C.Ordinal = Ordinal.value_or(0);
  if (llvm::Error Err = readExpansion(*Obj, C.Expansion))
    return std::move(Err);

  const llvm::json::Value *Callee = Obj->get("callee");
  if (Callee) {
    if (Kind == CallKind::Indirect)
      return makeSawButExpectedError(*Callee,
                                     "no key 'callee' in an indirect call");
    const Object *CalleeObj = Callee->getAsObject();
    if (!CalleeObj)
      return makeSawButExpectedError(*Callee, "an entity id at key 'callee'");
    llvm::Expected<EntityId> Id = FromJSON(*CalleeObj);
    if (!Id)
      return Id.takeError();
    C.Callee = *Id;
  } else if (Kind != CallKind::Indirect) {
    return makeSawButExpectedError(*Obj, "an object with a key 'callee'");
  }

  if (llvm::Error Err =
          readOptionalUnsigned(*Obj, "contract", C.ContractOrdinal))
    return std::move(Err);
  if (C.ContractOrdinal &&
      (!C.Callee ||
       llvm::none_of(Summary.Obligations, [&](const Obligation &O) {
         return O.Category == ObligationCategory::Bounds && O.File == C.File &&
                O.Line == C.Line && O.Column == C.Column &&
                O.Expansion == C.Expansion && O.Ordinal == *C.ContractOrdinal;
       })))
    return makeSawButExpectedError(
        *Obj->get("contract"), "the ordinal of a bounds obligation at the "
                               "location of the call, in a call with a callee");

  if (const llvm::json::Value *ArgsValue = Obj->get("args")) {
    const Array *Args = ArgsValue->getAsArray();
    if (!Args)
      return makeSawButExpectedError(*ArgsValue, "an array at key 'args'");
    if (Kind == CallKind::Indirect)
      return makeSawButExpectedError(*ArgsValue,
                                     "no key 'args' in an indirect call");
    for (const llvm::json::Value &ArgValue : *Args) {
      llvm::Expected<CallArgument> A =
          readArgument(ArgValue, &ArgValue - Args->data());
      if (!A)
        return A.takeError();
      if (!C.Arguments.empty() && C.Arguments.back().Param >= A->Param)
        return makeSawButExpectedError(ArgValue,
                                       "an argument for a parameter after %u",
                                       C.Arguments.back().Param);
      C.Arguments.push_back(std::move(*A));
    }
  }
  if (const llvm::json::Value *This = Obj->get("this")) {
    if (Kind == CallKind::Indirect)
      return makeSawButExpectedError(*This,
                                     "no key 'this' in an indirect call");
    llvm::Expected<CallArgument> A = readArgument(*This, ImplicitObjectParam);
    if (!A)
      return A.takeError();
    C.Arguments.push_back(std::move(*A));
  }

  if (const llvm::json::Value *Value = Obj->get("if_unresolved")) {
    if (Kind == CallKind::Indirect)
      return makeSawButExpectedError(
          *Value, "an array at key 'if_unresolved', in a call with a callee");
    if (llvm::Error Err =
            readObligations(*Value, Summary.Files.size(), FromJSON,
                            UnresolvedOrdinalBase, C.IfUnresolved))
      return std::move(Err);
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

  const Array *Files = Data.getArray("files");
  if (!Files)
    return makeSawButExpectedError(Data, "an array at key 'files'");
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
    return makeSawButExpectedError(*Data.get("files"),
                                   "the entity ids of files, unique");

  const llvm::json::Value *Obligations = Data.get("obligations");
  if (!Obligations || !Obligations->getAsArray())
    return makeSawButExpectedError(Data, "an array at key 'obligations'");
  if (llvm::Error Err =
          readObligations(*Obligations, Summary->Files.size(), FromJSON,
                          /*Base=*/0, Summary->Obligations))
    return std::move(Err);

  if (const llvm::json::Value *CallsValue = Data.get("calls")) {
    const Array *Calls = CallsValue->getAsArray();
    if (!Calls)
      return makeSawButExpectedError(*CallsValue, "an array at key 'calls'");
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

  if (const llvm::json::Value *ViewsValue = Data.get("views")) {
    const Array *Views = ViewsValue->getAsArray();
    if (!Views)
      return makeSawButExpectedError(*ViewsValue, "an array at key 'views'");
    for (const llvm::json::Value &V : *Views) {
      const Object *Obj = V.getAsObject();
      const Object *DeclObj = Obj ? Obj->getObject("decl") : nullptr;
      std::optional<llvm::StringRef> Shape =
          Obj ? Obj->getString("shape") : std::nullopt;
      if (!DeclObj || !Shape || Shape->empty())
        return makeSawButExpectedError(
            V, "an object with an entity id at key 'decl' and a non-empty "
               "string at key 'shape'");
      llvm::Expected<EntityId> Id = FromJSON(*DeclObj);
      if (!Id)
        return Id.takeError();
      NullabilityView View{*Id, Shape->str()};
      if (Obj->get("line")) {
        llvm::Expected<DeclarationLocation> At =
            readLocation(*Obj, Summary->Files.size());
        if (!At)
          return At.takeError();
        View.At = *At;
      }
      Summary->Views.push_back(std::move(View));
    }
  }

  if (const llvm::json::Value *OpenValue = Data.get("open_non_null")) {
    const Array *Open = OpenValue->getAsArray();
    if (!Open)
      return makeSawButExpectedError(*OpenValue,
                                     "an array at key 'open_non_null'");
    for (const llvm::json::Value &V : *Open) {
      const Object *Obj = V.getAsObject();
      if (!Obj)
        return makeSawButExpectedError(V, "an object");
      llvm::Expected<DeclarationLocation> D =
          readLocation(*Obj, Summary->Files.size());
      if (!D)
        return D.takeError();
      Summary->OpenNonNull.push_back(*D);
    }
    llvm::sort(Summary->OpenNonNull);
    Summary->OpenNonNull.erase(llvm::unique(Summary->OpenNonNull),
                               Summary->OpenNonNull.end());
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

  if (const llvm::json::Value *DefValue = Data.get("definition")) {
    const Object *Def = DefValue->getAsObject();
    if (!Def)
      return makeSawButExpectedError(*DefValue,
                                     "an object at key 'definition'");
    FunctionDefinition D;
    for (auto [Field, Key] :
         {std::pair{&D.Line, "line"}, std::pair{&D.Column, "column"}}) {
      llvm::Expected<unsigned> Value = readUnsigned(*Def, Key);
      if (!Value)
        return Value.takeError();
      *Field = *Value;
    }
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
    if (llvm::Error Err = readParams(*Def, "trusted_params", D.TrustedParams))
      return std::move(Err);
    if (const llvm::json::Value *AnnotationsValue = Def->get("annotations")) {
      const Array *Annotations = AnnotationsValue->getAsArray();
      if (!Annotations)
        return makeSawButExpectedError(*AnnotationsValue,
                                       "an array at key 'annotations'");
      for (const llvm::json::Value &V : *Annotations) {
        llvm::Expected<CheckedAnnotation> A =
            readAnnotation(V, Summary->Files.size());
        if (!A)
          return A.takeError();
        if (!D.Annotations.empty() && D.Annotations.back().key() >= A->key())
          return makeSawButExpectedError(
              V, "annotations sorted by kind and parameter, and unique");
        if (llvm::Error Err =
                readElsewhere(*V.getAsObject(), Summary->Files.size(),
                              A->At.File, A->AtElsewhere))
          return std::move(Err);
        D.Annotations.push_back(*A);
      }
    }
    if (llvm::Error Err =
            readElsewhere(*Def, Summary->Files.size(), D.File, D.Elsewhere))
      return std::move(Err);
    Summary->Definition = D;
  }

  if (const llvm::json::Value *Name = Data.get("name")) {
    std::optional<llvm::StringRef> S = Name->getAsString();
    if (!S || S->empty())
      return makeSawButExpectedError(*Name, "a non-empty string at key 'name'");
    Summary->ReadableName = S->str();
  }
  if (llvm::Error Err =
          readOptionalUnsigned(Data, "name_file", Summary->NameFile))
    return std::move(Err);
  if (Summary->NameFile && *Summary->NameFile >= Summary->Files.size())
    return makeSawButExpectedError(*Data.get("name_file"),
                                   "a file index less than %zu",
                                   Summary->Files.size());
  if (const llvm::json::Value *V = Data.get("name_files_elsewhere")) {
    const Array *List = V->getAsArray();
    if (!List || List->empty() || !Summary->NameFile)
      return makeSawButExpectedError(
          *V, "a non-empty array at key 'name_files_elsewhere', with a key "
              "'name_file'");
    for (const llvm::json::Value &F : *List) {
      std::optional<int64_t> Int = F.getAsInteger();
      int64_t Previous = Summary->NameFilesElsewhere.empty()
                             ? int64_t(-1)
                             : Summary->NameFilesElsewhere.back();
      if (!Int || *Int <= Previous || *Int == *Summary->NameFile ||
          *Int >= int64_t(Summary->Files.size()))
        return makeSawButExpectedError(
            F,
            "file indices less than %zu, increasing, other than "
            "'name_file'",
            Summary->Files.size());
      Summary->NameFilesElsewhere.push_back(static_cast<unsigned>(*Int));
    }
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
    const Array *TUViews = Obj ? Obj->getArray("views") : nullptr;
    if (!Roots || !TUViews)
      return makeSawButExpectedError(
          *TU, "an object with 'system_roots' and 'views' at key "
               "'translation_unit'");
    if (!Summary->empty() || Summary->Definition || !Summary->Files.empty() ||
        !Summary->ReadableName.empty())
      return makeSawButExpectedError(
          *TU, "a summary with nothing but 'translation_unit'");
    Summary->TranslationUnit.emplace();
    if (llvm::Error Err =
            readRoots(*Roots, Summary->TranslationUnit->SystemRoots))
      return std::move(Err);
    // As the views of a contributor, but never located: a marker has no
    // files.
    for (const llvm::json::Value &V : *TUViews) {
      const Object *ViewObj = V.getAsObject();
      const Object *DeclObj = ViewObj ? ViewObj->getObject("decl") : nullptr;
      std::optional<llvm::StringRef> Shape =
          ViewObj ? ViewObj->getString("shape") : std::nullopt;
      if (!DeclObj || !Shape || Shape->empty() || ViewObj->size() != 2)
        return makeSawButExpectedError(
            V, "an object with nothing but an entity id at key 'decl' and a "
               "non-empty string at key 'shape'");
      llvm::Expected<EntityId> Id = FromJSON(*DeclObj);
      if (!Id)
        return Id.takeError();
      Summary->TranslationUnit->Views.push_back({*Id, Shape->str()});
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
//    "entities": [{"id": <entity id>, "name": "WTF::RefPtr::get",
//                  "file": 0, "internal": true}],
//    "sources": [[{"file": 0, "line": 9, "column": 3, "slot": "lifetime",
//                  "function": <entity id>, "count": 2}]],
//    "charges": [
//      {"category": "null", "file": 0, "line": 3, "column": 5,
//       "by": "known-non-null", "owners": 0},
//      {"origin": "call", "file": 0, "line": 4, "column": 3, "ordinal": 1,
//       "callee": <entity id>, "param": 0, "counts": 0,
//       "lifetime": "lifetime-safety", "if": {...},
//       "escape": "static-storage", "forwards": 1, "override": <entity id>,
//       "owners": 1, "sources": 0},
//      {"origin": "body-fallback", "file": 0, "line": 1, "column": 5,
//       "callee": <entity id>, "param": 0, "counts": 0, "own": 1,
//       "through": 1},
//      {"origin": "indirect-call", "file": 0, "line": 6, "column": 3,
//       "owners": 2}]}
//
// A charge is located as an obligation, with "expansion" and "ordinal" when
// they are not 0, and "origin" omitted for "body". A body charge has its
// "category", and "by", "if" and "trusts" as an obligation (the class it
// trusts one of "entities" with "owner_invariant", the declaration one with
// "trusted_at", the callee whose `lifetimebound` it trusts one of
// "entities", with "trusted_at" if the link unit does not define it). The
// other charges but
// indirect calls have the index of their row of "counts", which maps the
// name of each slot of ExportCounts to its count, omitted when 0: a number,
// or a string of decimal digits above 2^53, which JSON numbers do not
// represent exactly everywhere. A call has what its argument knows as an
// argument of a summary does, and, for a virtual call charged one method of
// the family, that method as "override" (one of "entities"). The charges in
// code have the index of the set
// of their owners in "owners"; the calls and fallbacks the row of what their
// callee exports itself as "own" (when not all of "counts"), and the set of
// the functions the rest comes from as "through" in "owners", or
// "through_truncated": true, and the index of the set of their sources in
// "sources", if known: each source is located as an obligation, with the
// name of its slot, the function exporting it (one of "entities") and its
// count (as in "counts"). "entities" names the entities with a summary
// that the charges refer to, sorted by id ("file" and "internal" omitted when
// unknown and false; an owner class that charges trust has where it is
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
// "entities") as "function", sorted by function, kind and parameter. Old
// results without "owners", "entities", "sources", "system_roots" or
// "annotations" are read as having none. Keys with their default value are
// omitted. The rows, the sets of owners and the sets of sources are sorted and
// unique, and the charges sorted by key and unique.

static void serializeLocation(Object &Obj, const ChargeLocation &L) {
  Obj["file"] = L.File;
  Obj["line"] = L.Line;
  Obj["column"] = L.Column;
  serializeExpansion(Obj, L.Expansion);
  if (L.Ordinal)
    Obj["ordinal"] = L.Ordinal;
}

static llvm::json::Value serializeCount(uint64_t N) {
  constexpr uint64_t Exact = uint64_t(1) << 53;
  if (N <= Exact)
    return static_cast<int64_t>(N);
  return std::to_string(N);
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
    serializeLocation(Obj, C.At);
    switch (C.Origin) {
    case ChargeOrigin::Body:
      Obj["category"] = toString(C.Category);
      if (C.By != Mechanism::None)
        Obj["by"] = toString(C.By);
      serializeConditional(Obj, C.Conditional);
      if (C.Trusts)
        Obj["trusts"] = ToJSON(*C.Trusts);
      break;
    case ChargeOrigin::Call:
      if (C.LifetimeBy != Mechanism::None)
        Obj["lifetime"] = toString(C.LifetimeBy);
      serializeConditional(Obj, C.Conditional);
      if (C.EscapeBy != Mechanism::None)
        Obj["escape"] = toString(C.EscapeBy);
      if (C.IntoBy != Mechanism::None)
        Obj["into"] = toString(C.IntoBy);
      if (C.Forwards)
        Obj["forwards"] = *C.Forwards;
      if (C.Override)
        Obj["override"] = ToJSON(*C.Override);
      [[fallthrough]];
    case ChargeOrigin::BodyFallback:
    case ChargeOrigin::ApiFallback:
      if (C.Param)
        Obj["param"] = *C.Param;
      Obj["counts"] = C.Counts;
      if (C.Own)
        Obj["own"] = *C.Own;
      if (C.Through)
        Obj["through"] = *C.Through;
      if (C.ThroughTruncated)
        Obj["through_truncated"] = true;
      if (C.Sources)
        Obj["sources"] = *C.Sources;
      break;
    case ChargeOrigin::IndirectCall:
      break;
    }
    if (C.Callee)
      Obj["callee"] = ToJSON(*C.Callee);
    if (C.Owners)
      Obj["owners"] = *C.Owners;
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
    Object Obj{{"id", ToJSON(E.Id)}, {"name", E.Name}};
    if (E.File)
      Obj["file"] = *E.File;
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
  Array Sources;
  for (const std::vector<ChargeSource> &Set : R.Sources) {
    Array Items;
    for (const ChargeSource &S : Set) {
      Object Obj;
      serializeLocation(Obj, S.At);
      Obj["slot"] = ExportCounts::getName(S.Slot);
      Obj["function"] = ToJSON(S.Function);
      Obj["count"] = serializeCount(S.Count);
      Items.push_back(std::move(Obj));
    }
    Sources.push_back(std::move(Items));
  }
  Object Result{
      {"files", std::move(Files)},     {"counts", std::move(Counts)},
      {"owners", std::move(Owners)},   {"entities", std::move(Entities)},
      {"sources", std::move(Sources)}, {"charges", std::move(Charges)}};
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
    Annotations.push_back(std::move(Obj));
  }
  if (!Annotations.empty())
    Result["annotations"] = std::move(Annotations);
  return Result;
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

static llvm::Expected<ExportCounts> readCounts(const llvm::json::Value &V) {
  const Object *Obj = V.getAsObject();
  if (!Obj)
    return makeSawButExpectedError(V, "an object");
  ExportCounts Row;
  for (const auto &[Key, Value] : *Obj) {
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

/// Reads the location of a charge or of a source, written by
/// serializeLocation.
static llvm::Error readLocation(const Object &Obj, size_t NumFiles,
                                ChargeLocation &At) {
  for (auto [Field, Key] :
       {std::pair{&At.File, "file"}, std::pair{&At.Line, "line"},
        std::pair{&At.Column, "column"}}) {
    llvm::Expected<unsigned> Value = readUnsigned(Obj, Key);
    if (!Value)
      return Value.takeError();
    *Field = *Value;
  }
  if (At.File >= NumFiles)
    return makeSawButExpectedError(*Obj.get("file"),
                                   "a file index less than %zu", NumFiles);
  if (llvm::Error Err = readExpansion(Obj, At.Expansion))
    return Err;
  std::optional<unsigned> Ordinal;
  if (llvm::Error Err = readOptionalUnsigned(Obj, "ordinal", Ordinal))
    return Err;
  At.Ordinal = Ordinal.value_or(0);
  return llvm::Error::success();
}

static llvm::Expected<ChargeSource>
readSource(const llvm::json::Value &V, size_t NumFiles,
           JSONFormat::EntityIdFromJSONFn FromJSON) {
  const Object *Obj = V.getAsObject();
  if (!Obj)
    return makeSawButExpectedError(V, "an object");
  for (const auto &[Key, Value] : *Obj)
    if (!llvm::is_contained({"file", "line", "column", "expansion", "ordinal",
                             "slot", "function", "count"},
                            llvm::StringRef(Key)))
      return makeSawButExpectedError(*Obj, "no key '%s' in a source",
                                     Key.str().c_str());
  ChargeLocation At;
  if (llvm::Error Err = readLocation(*Obj, NumFiles, At))
    return std::move(Err);
  std::optional<llvm::StringRef> SlotName = Obj->getString("slot");
  std::optional<ExportCounts::Slot> Slot =
      SlotName ? slotFromName(*SlotName) : std::nullopt;
  if (!Slot)
    return makeSawButExpectedError(*Obj, "an export slot at key 'slot'");
  const Object *Function = Obj->getObject("function");
  if (!Function)
    return makeSawButExpectedError(*Obj, "an entity id at key 'function'");
  llvm::Expected<EntityId> Id = FromJSON(*Function);
  if (!Id)
    return Id.takeError();
  const llvm::json::Value *Count = Obj->get("count");
  if (!Count)
    return makeSawButExpectedError(*Obj, "a count at key 'count'");
  llvm::Expected<uint64_t> N = readCount(*Count);
  if (!N)
    return N.takeError();
  return ChargeSource{At, *Slot, *Id, *N};
}

static llvm::Expected<ChargedObligation>
readCharge(const llvm::json::Value &V, size_t NumFiles, size_t NumRows,
           size_t NumOwners, size_t NumSources,
           JSONFormat::EntityIdFromJSONFn FromJSON) {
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
      "origin", "file", "line", "column", "expansion", "ordinal", "callee"};
  switch (C.Origin) {
  case ChargeOrigin::Body: {
    Allowed.append({"category", "by", "if", "trusts", "owners"});
    const llvm::json::Value *Category = Obj->get("category");
    std::optional<llvm::StringRef> Name =
        Category ? Category->getAsString() : std::nullopt;
    std::optional<ObligationCategory> Cat =
        Name ? categoryFromString(*Name) : std::nullopt;
    if (!Cat)
      return makeSawButExpectedError(*Obj, "a category at key 'category'");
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
      void addConditional(Mechanism M, bool Suppressed) {
        Out.push_back({M, Suppressed});
      }
    } R{C.Conditional};
    if (llvm::Error Err =
            readConditional(*Obj, C.By != Mechanism::None, "by", R))
      return std::move(Err);
    if (llvm::Error Err = readTrusts(*Obj, C.Category, C.By, ExportKind::Opaque,
                                     FromJSON, C.Trusts))
      return std::move(Err);
    break;
  }
  case ChargeOrigin::Call: {
    Allowed.append(
        {"lifetime", "if", "escape", "into", "forwards", "override", "owners"});
    CallArgument A{0};
    if (llvm::Error Err = readMechanism(
            *Obj, "lifetime",
            {Mechanism::LifetimeSafety, Mechanism::StaticStorage}, A.Lifetime))
      return std::move(Err);
    if (llvm::Error Err =
            readConditional(*Obj, A.Lifetime != Mechanism::None, "lifetime", A))
      return std::move(Err);
    if (llvm::Error Err =
            readMechanism(*Obj, "escape", {Mechanism::StaticStorage}, A.Escape))
      return std::move(Err);
    if (llvm::Error Err =
            readMechanism(*Obj, "into", {Mechanism::OwnStorage}, A.Into))
      return std::move(Err);
    if (llvm::Error Err = readOptionalUnsigned(*Obj, "forwards", A.Forwards))
      return std::move(Err);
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
    Allowed.append(
        {"param", "counts", "own", "through", "through_truncated", "sources"});
    if (llvm::Error Err = readOptionalUnsigned(*Obj, "param", C.Param))
      return std::move(Err);
    llvm::Expected<unsigned> Row = readUnsigned(*Obj, "counts");
    if (!Row)
      return Row.takeError();
    if (*Row >= NumRows)
      return makeSawButExpectedError(*Obj->get("counts"),
                                     "a row of counts less than %zu", NumRows);
    C.Counts = *Row;
    if (llvm::Error Err = readOptionalUnsigned(*Obj, "own", C.Own))
      return std::move(Err);
    if (C.Own && *C.Own >= NumRows)
      return makeSawButExpectedError(*Obj->get("own"),
                                     "a row of counts less than %zu", NumRows);
    if (llvm::Error Err = readOptionalUnsigned(*Obj, "through", C.Through))
      return std::move(Err);
    if (C.Through && *C.Through >= NumOwners)
      return makeSawButExpectedError(
          *Obj->get("through"), "a set of owners less than %zu", NumOwners);
    if (const llvm::json::Value *T = Obj->get("through_truncated")) {
      if (T->getAsBoolean() != true || C.Through)
        return makeSawButExpectedError(
            *T, "'through_truncated': true, without 'through'");
      C.ThroughTruncated = true;
    }
    if (llvm::Error Err = readOptionalUnsigned(*Obj, "sources", C.Sources))
      return std::move(Err);
    if (C.Sources && *C.Sources >= NumSources)
      return makeSawButExpectedError(
          *Obj->get("sources"), "a set of sources less than %zu", NumSources);
    break;
  }
  case ChargeOrigin::IndirectCall:
    Allowed.append({"owners"});
    break;
  }
  for (const auto &[Key, Value] : *Obj)
    if (!llvm::is_contained(Allowed, llvm::StringRef(Key)))
      return makeSawButExpectedError(*Obj, "no key '%s' in a charge from '%s'",
                                     Key.str().c_str(),
                                     toString(C.Origin).str().c_str());
  if (Obj->get("callee")) {
    const Object *Callee = Obj->getObject("callee");
    if (!Callee)
      return makeSawButExpectedError(*Obj, "an entity id at key 'callee'");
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
    std::optional<llvm::StringRef> Name =
        E ? E->getString("name") : std::nullopt;
    if (!IdObj || !Name)
      return makeSawButExpectedError(V, "an entity with an 'id' and a 'name'");
    llvm::Expected<EntityId> Id = FromJSON(*IdObj);
    if (!Id)
      return Id.takeError();
    ChargedEntity Entity{*Id, Name->str(), std::nullopt, false};
    if (llvm::Error Err = readOptionalUnsigned(*E, "file", Entity.File))
      return std::move(Err);
    if (Entity.File && *Entity.File >= Result->Files.size())
      return makeSawButExpectedError(
          *E->get("file"), "a file index less than %zu", Result->Files.size());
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
  const Array *Sources = Obj.getArray("sources");
  if (!Sources && Obj.get("sources"))
    return makeSawButExpectedError(Obj, "an array at key 'sources'");
  for (const llvm::json::Value &V : Sources ? *Sources : NoOwners) {
    const Array *Items = V.getAsArray();
    if (!Items || Items->empty())
      return makeSawButExpectedError(V, "a non-empty array of sources");
    std::vector<ChargeSource> Set;
    for (const llvm::json::Value &Item : *Items) {
      llvm::Expected<ChargeSource> S =
          readSource(Item, Result->Files.size(), FromJSON);
      if (!S)
        return S.takeError();
      if (!Result->getEntity(S->Function))
        return makeSawButExpectedError(
            Item, "a source whose 'function' is one of 'entities'");
      if (!Set.empty() && !(Set.back() < *S))
        return makeSawButExpectedError(Item, "sources sorted and unique");
      Set.push_back(*S);
    }
    if (!Result->Sources.empty() && !(Result->Sources.back() < Set))
      return makeSawButExpectedError(V, "sets of sources sorted and unique");
    Result->Sources.push_back(std::move(Set));
  }
  const Array *Charges = Obj.getArray("charges");
  if (!Charges)
    return makeSawButExpectedError(Obj, "an array at key 'charges'");
  for (const llvm::json::Value &V : *Charges) {
    llvm::Expected<ChargedObligation> C =
        readCharge(V, Result->Files.size(), Result->Counts.size(),
                   Result->Owners.size(), Result->Sources.size(), FromJSON);
    if (!C)
      return C.takeError();
    if (C->Trusts) {
      const ChargedEntity *E = Result->getEntity(*C->Trusts);
      bool Owner = C->By == Mechanism::OwnerInvariant;
      // A callee whose `lifetimebound` is trusted is defined in the link unit
      // (its annotations are among "annotations") or declared outside it.
      if (!E || !(Owner ? E->OwnerInvariant.has_value()
                        : C->By == Mechanism::LifetimeBound ||
                              E->TrustedAt.has_value()))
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
      llvm::Expected<CheckedAnnotation> A =
          readAnnotation(AV, Result->Files.size());
      if (!A)
        return A.takeError();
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
      AnnotationRecord R{*Function, *A};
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
  return std::move(Result);
}

static JSONFormat::AnalysisResultRegistry::Add<UnsafetyScoreResult>
    RegisterResult(serializeResult, deserializeResult);

namespace clang::ssaf {
// NOLINTNEXTLINE(misc-use-internal-linkage)
volatile int UnsafetyScoreJSONFormatAnchorSource = 0;
} // namespace clang::ssaf
