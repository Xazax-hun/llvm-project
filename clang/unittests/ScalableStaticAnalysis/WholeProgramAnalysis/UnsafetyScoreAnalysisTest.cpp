//===- UnsafetyScoreAnalysisTest.cpp --------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScoreAnalysis.h"
#include "../TestFixture.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "clang/ScalableStaticAnalysis/Analyses/VirtualMethodFamily/VirtualMethodFamily.h"
#include "clang/ScalableStaticAnalysis/Core/EntityLinker/LUSummary.h"
#include "clang/ScalableStaticAnalysis/Core/Model/BuildNamespace.h"
#include "clang/ScalableStaticAnalysis/Core/Model/EntityId.h"
#include "clang/ScalableStaticAnalysis/Core/Model/EntityLinkage.h"
#include "clang/ScalableStaticAnalysis/Core/Model/EntityName.h"
#include "clang/ScalableStaticAnalysis/Core/WholeProgramAnalysis/AnalysisDriver.h"
#include "clang/ScalableStaticAnalysis/Core/WholeProgramAnalysis/WPASuite.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using namespace clang;
using namespace ssaf;

namespace {

void describeLocation(llvm::raw_ostream &OS, const ChargeLocation &L) {
  OS << L.Line;
  if (L.Column != 1)
    OS << ":" << L.Column;
  if (L.Expansion)
    OS << "~" << L.Expansion;
  if (L.Ordinal)
    OS << "." << L.Ordinal;
}

/// A charge, written compactly:
///  - body:category@line[=mechanism][?conditional[!]]
///  - call@line[#param] [counts] [lifetime=..] [?..] [escape=..] [into=..]
///    [fwd=k]
///  - body-fallback@line[#param] [counts], likewise api-fallback
///  - indirect-call@line
/// with line[:column][~expansion][.ordinal] for a location (column 1 and
/// expansion 0 are left out) and counts as "slot=count,...".
std::string describe(const ChargedObligation &C, const UnsafetyScoreResult &R) {
  std::string S;
  llvm::raw_string_ostream OS(S);
  OS << toString(C.Origin);
  if (C.Origin == ChargeOrigin::Body)
    OS << ":" << toString(C.Category);
  OS << "@";
  describeLocation(OS, C.At);
  if (C.Param)
    OS << "#" << *C.Param;
  if (C.Origin != ChargeOrigin::Body &&
      C.Origin != ChargeOrigin::IndirectCall) {
    OS << " [";
    bool First = true;
    for (unsigned I = 0; I < ExportCounts::NumSlots; ++I) {
      auto Slot = static_cast<ExportCounts::Slot>(I);
      if (uint64_t N = R.Counts[C.Counts][Slot]) {
        OS << (First ? "" : ",") << ExportCounts::getName(Slot) << "=" << N;
        First = false;
      }
    }
    OS << "]";
  }
  if (C.By != Mechanism::None)
    OS << "=" << toString(C.By);
  if (C.LifetimeBy != Mechanism::None)
    OS << " lifetime=" << toString(C.LifetimeBy);
  for (const ConditionalVerdict &V : C.Conditional)
    OS << (C.Origin == ChargeOrigin::Body ? "?" : " ?") << toString(V.By);
  if (C.EscapeBy != Mechanism::None)
    OS << " escape=" << toString(C.EscapeBy);
  if (C.IntoBy != Mechanism::None)
    OS << " into=" << toString(C.IntoBy);
  if (C.Forwards)
    OS << " fwd=" << *C.Forwards;
  return S;
}

class UnsafetyScoreAnalysisTest : public TestFixture {
protected:
  UnsafetyScoreAnalysisTest() {
    NestedBuildNamespace NS(
        {BuildNamespace(BuildNamespaceKind::LinkUnit, "TestLU")});
    LU = std::make_unique<LUSummary>(llvm::Triple("arm64-apple-macosx"), NS);
  }

  EntityId entity(llvm::StringRef Name) {
    auto It = Entities.find(Name.str());
    if (It != Entities.end())
      return It->second;
    NestedBuildNamespace NS(
        {BuildNamespace(BuildNamespaceKind::LinkUnit, "TestLU")});
    EntityId Id = getIdTable(*LU).getId(EntityName(Name.str(), "", NS));
    getLinkageTable(*LU).insert(
        {Id, EntityLinkage(EntityLinkageType::External)});
    Entities.emplace(Name.str(), Id);
    return Id;
  }

  /// The entity of the file \p Path, with its summary.
  EntityId file(llvm::StringRef Path) {
    EntityId Id = entity(getFileEntityUSR(Path));
    auto &S = getData(*LU)[UnsafetyScoreEntitySummary::summaryName()][Id];
    if (!S) {
      auto New = std::make_unique<UnsafetyScoreEntitySummary>();
      New->FilePath = Path.str();
      S = std::move(New);
    }
    return Id;
  }

  /// The summary of \p Name, created on first use, in "f.cpp": a function
  /// defined at line 900 + n (the n-th summary), Discardable unless set.
  UnsafetyScoreEntitySummary &summary(llvm::StringRef Name) {
    auto &Data = getData(*LU)[UnsafetyScoreEntitySummary::summaryName()];
    EntityId Id = entity(Name);
    if (!Data.count(Id)) {
      auto New = std::make_unique<UnsafetyScoreEntitySummary>();
      New->Files.push_back(file("f.cpp"));
      FunctionDefinition Def;
      Def.Line = 900 + ++NumSummaries;
      Def.Column = 1;
      Def.Vis = FunctionVisibility::Discardable;
      New->Definition = Def;
      Data[Id] = std::move(New);
    }
    return static_cast<UnsafetyScoreEntitySummary &>(*Data[Id]);
  }

  void define(llvm::StringRef Fn, unsigned Line, FunctionVisibility Vis) {
    summary(Fn).Definition->Line = Line;
    summary(Fn).Definition->Vis = Vis;
  }

  /// Adds to \p Fn an obligation at \p Line decided by \p By.
  Obligation &body(llvm::StringRef Fn, ObligationCategory Cat, unsigned Line,
                   Mechanism By = Mechanism::None, unsigned Column = 1) {
    Obligation O{Cat, 0, Line, Column};
    O.By = By;
    return summary(Fn).Obligations.emplace_back(O);
  }

  /// Adds to \p Fn an obligation at \p Line exported for \p Param, or, if it
  /// is Opaque without one, for \p Params.
  void exported(llvm::StringRef Fn, ObligationCategory Cat, unsigned Line,
                std::optional<unsigned> Param,
                ExportKind Kind = ExportKind::Argument,
                std::vector<unsigned> Params = {0, 1}) {
    Obligation O{Cat, 0, Line, 1};
    O.By = Mechanism::Exported;
    O.Export = Kind;
    O.Param = Param;
    if (Kind == ExportKind::Opaque && !Param)
      O.Params = std::move(Params);
    summary(Fn).Obligations.push_back(O);
  }

  /// Adds to \p Caller a call at \p Line of \p Callee (none: indirect).
  CallSite &call(llvm::StringRef Caller, std::optional<llvm::StringRef> Callee,
                 unsigned Line, std::vector<CallArgument> Args = {},
                 CallKind Kind = CallKind::Direct) {
    CallSite C{Kind, std::nullopt, 0, Line, 1};
    if (Callee)
      C.Callee = entity(*Callee);
    else
      C.Kind = CallKind::Indirect;
    C.Arguments = std::move(Args);
    return summary(Caller).Calls.emplace_back(std::move(C));
  }

  static CallArgument forwards(unsigned Param, unsigned From) {
    CallArgument A{Param};
    A.Forwards = From;
    return A;
  }

  static CallArgument known(unsigned Param,
                            Mechanism Lifetime = Mechanism::None) {
    CallArgument A{Param};
    A.Lifetime = Lifetime;
    return A;
  }

  void addressTaken(llvm::StringRef By, llvm::StringRef Fn) {
    summary(By).AddressTaken.push_back(entity(Fn));
  }

  /// Declares the virtual method \p Method with one parameter, overriding
  /// \p Overrides, and defines it unless \p Defined is false.
  void virtualMethod(llvm::StringRef Method,
                     std::vector<llvm::StringRef> Overrides = {},
                     bool Defined = true) {
    auto S = std::make_unique<VirtualMethodSummary>();
    S->ParamEntities.push_back(entity((Method + ".p").str()));
    for (llvm::StringRef O : Overrides)
      S->OverriddenMethods.push_back(entity(O));
    getData(*LU)[VirtualMethodSummary::summaryName()][entity(Method)] =
        std::move(S);
    if (Defined)
      summary(Method).Definition->Virtual = true;
  }

  /// Runs the analysis and \returns the charges, described.
  std::vector<std::string> charges() {
    AnalysisDriver Driver(std::move(LU));
    auto Suite = Driver.run<UnsafetyScoreResult>();
    if (!Suite) {
      ADD_FAILURE() << llvm::toString(Suite.takeError());
      return {};
    }
    auto Result = Suite->get<UnsafetyScoreResult>();
    if (!Result) {
      ADD_FAILURE() << llvm::toString(Result.takeError());
      return {};
    }
    R = *Result;
    std::vector<std::string> Out;
    for (const ChargedObligation &C : R.Charges)
      Out.push_back(describe(C, R));
    return Out;
  }

  /// \returns the obligations of \p Cat the charges of \p Origin count as
  /// unsafe (with no conditional mechanism in force), once charges() ran.
  uint64_t unsafe(ObligationCategory Cat, ChargeOrigin Origin) const {
    uint64_t Total = 0;
    for (const ChargedObligation &C : R.Charges)
      if (C.Origin == Origin)
        R.forEachPart(C, [&](const ChargePart &P) {
          if (P.Category == Cat && P.By == Mechanism::None)
            Total += P.Count;
        });
    return Total;
  }

  /// \returns the callee of the only charge described as \p Description.
  std::optional<EntityId> calleeOf(llvm::StringRef Description) const {
    for (const ChargedObligation &C : R.Charges)
      if (describe(C, R) == Description)
        return C.Callee;
    return std::nullopt;
  }

  std::unique_ptr<LUSummary> LU;
  std::map<std::string, EntityId> Entities;
  unsigned NumSummaries = 0;
  UnsafetyScoreResult R;

  static constexpr auto Null = ObligationCategory::Null;
  static constexpr auto Lifetime = ObligationCategory::Lifetime;
  static constexpr auto Bounds = ObligationCategory::Bounds;
  static constexpr auto Cast = ObligationCategory::Cast;
  static constexpr auto Union = ObligationCategory::Union;
  static constexpr auto Escape = ObligationCategory::Escape;
  static constexpr auto Overflow = ObligationCategory::Overflow;
  static constexpr auto AtCall = ChargeOrigin::Call;
};

using Charges = std::vector<std::string>;

TEST(UnsafetyScoreResultTest, ChargeOriginNames) {
  for (ChargeOrigin O :
       {ChargeOrigin::Body, ChargeOrigin::Call, ChargeOrigin::BodyFallback,
        ChargeOrigin::ApiFallback, ChargeOrigin::IndirectCall})
    EXPECT_EQ(chargeOriginFromString(toString(O)), O);
  EXPECT_EQ(chargeOriginFromString("nonsense"), std::nullopt);
}

//===----------------------------------------------------------------------===//
// Body obligations
//===----------------------------------------------------------------------===//

TEST_F(UnsafetyScoreAnalysisTest, BodyObligationsAreDeduplicated) {
  // Two instantiations of a template: the same locations.
  for (llvm::StringRef Fn : {"t<int>", "t<long>"}) {
    body(Fn, Overflow, 1);
    body(Fn, Lifetime, 3, Mechanism::LifetimeSafety);
  }
  body("t<int>", Null, 2, Mechanism::KnownNonNull);
  body("t<long>", Null, 2);
  body("t<int>", Null, 4).addConditional(Mechanism::WebKitRefCounted);
  body("t<long>", Null, 4, Mechanism::KnownNonNull);
  EXPECT_EQ(charges(), (Charges{"body:overflow@1", "body:null@2",
                                "body:lifetime@3=lifetime-safety",
                                "body:null@4?webkit-ref-counted"}));
}

TEST_F(UnsafetyScoreAnalysisTest, LocationsColumnsOrdinalsAndExpansions) {
  body("f", Null, 1);
  body("f", Null, 1).Ordinal = 1;
  body("f", Null, 1, Mechanism::None, 5);
  // The functions of distinct expansions of a macro.
  body("a", Null, 2).Expansion = 7;
  body("b", Null, 2).Expansion = 8;
  EXPECT_EQ(charges(), (Charges{"body:null@1", "body:null@1.1", "body:null@1:5",
                                "body:null@2~7", "body:null@2~8"}));
}

TEST_F(UnsafetyScoreAnalysisTest, ExportedAreNotMergedWithBodyObligations) {
  // One instantiation exports what another charges in its body.
  exported("t<int*>", Cast, 1, 0);
  body("t<int[]>", Cast, 1);
  call("use", "t<int*>", 5);
  EXPECT_EQ(charges(), (Charges{"body:cast@1", "call@5#0 [cast=1]"}));
}

//===----------------------------------------------------------------------===//
// Charging at calls
//===----------------------------------------------------------------------===//

TEST_F(UnsafetyScoreAnalysisTest, ChargedAtEachCallWithASharedRow) {
  exported("deref", Cast, 1, 0);
  exported("deref", Lifetime, 1, 0);
  call("a", "deref", 10);
  call("b", "deref", 20);
  EXPECT_EQ(charges(), (Charges{"call@10#0 [lifetime=1,cast=1]",
                                "call@20#0 [lifetime=1,cast=1]"}));
  EXPECT_EQ(R.Counts.size(), 1u);
  EXPECT_EQ(calleeOf("call@10#0 [lifetime=1,cast=1]"), entity("deref"));
}

TEST_F(UnsafetyScoreAnalysisTest, WhatTheArgumentKnowsDecides) {
  exported("deref", Cast, 1, 0);
  exported("deref", Union, 1, 0);
  exported("deref", Lifetime, 1, 0);
  exported("deref", Bounds, 2, 0);
  call("a", "deref", 10, {known(0, Mechanism::LifetimeSafety)});
  CallArgument Guarded = known(0);
  Guarded.addConditional(Mechanism::WebKitRefCounted);
  call("b", "deref", 20, {Guarded});
  call("c", "deref", 30);
  EXPECT_EQ(charges(),
            (Charges{"call@10#0 [lifetime=1,bounds=1,cast=1,union=1] "
                     "lifetime=lifetime-safety",
                     "call@20#0 [lifetime=1,bounds=1,cast=1,union=1] "
                     "?webkit-ref-counted",
                     "call@30#0 [lifetime=1,bounds=1,cast=1,union=1]"}));
  // The conditional decides when in force; nothing does at 30.
  EXPECT_EQ(unsafe(Lifetime, AtCall), 2u);
  EXPECT_EQ(unsafe(Bounds, AtCall), 3u);
  EXPECT_EQ(unsafe(Cast, AtCall), 3u);
  EXPECT_EQ(unsafe(Union, AtCall), 3u);
}

TEST_F(UnsafetyScoreAnalysisTest, OpaqueExportsAreNotDecided) {
  exported("load", Lifetime, 1, 0, ExportKind::Opaque);
  exported("lambda", Lifetime, 2, std::nullopt, ExportKind::Opaque);
  call("a", "load", 10, {known(0, Mechanism::LifetimeSafety)});
  call("a", "lambda", 11);
  EXPECT_EQ(charges(),
            (Charges{"call@10#0 [lifetime-opaque=1] lifetime=lifetime-safety",
                     "call@11 [lifetime-opaque=1]"}));
  EXPECT_EQ(unsafe(Lifetime, AtCall), 2u);
}

TEST_F(UnsafetyScoreAnalysisTest, ImplicitObjectTakesOnlyCastAndUnion) {
  constexpr unsigned This = ImplicitObjectParam;
  // helper(T *p) { p->x; static_cast<D *>(p); }
  exported("helper", Lifetime, 1, 0);
  exported("helper", Cast, 2, 0);
  // T::get() { return u.f; }  T::m() { helper(this); return get(); }
  exported("get", Union, 3, This);
  call("m", "helper", 10, {forwards(0, This)});
  call("m", "get", 11, {forwards(This, This)});
  // b() { T t; t.m(); }  c() { T t; t.m(); }
  call("b", "m", 20);
  call("c", "m", 30);
  // The lifetime of `this` is not the callers' of m: it is charged at the
  // call in m. The cast and the union read are charged at each call of m.
  EXPECT_EQ(charges(), (Charges{"call@10#0 [lifetime=1]",
                                "call@20#4294967295 [cast=1,union=1]",
                                "call@30#4294967295 [cast=1,union=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, ForwardingChains) {
  exported("deref", Cast, 1, 0);
  exported("deref", Lifetime, 1, 0);
  // mid(p) { return deref(p); }, top(p) { return mid(p); }
  call("mid", "deref", 2, {forwards(0, 0)});
  call("top", "mid", 3, {forwards(0, 0)});
  call("use", "top", 4);
  EXPECT_EQ(charges(), (Charges{"call@4#0 [lifetime=1,cast=1]"}));
  EXPECT_EQ(calleeOf("call@4#0 [lifetime=1,cast=1]"), entity("top"));
}

TEST_F(UnsafetyScoreAnalysisTest, ForwardingArgumentDecidesSome) {
  exported("deref", Cast, 1, 0);
  exported("deref", Lifetime, 1, 0);
  // mid(p) { int x; return deref(&x) + deref(p); }: the lifetime of what
  // the call passes is proven, and what it does not decide is mid's.
  CallArgument Checked = forwards(0, 0);
  Checked.Lifetime = Mechanism::LifetimeSafety;
  call("mid", "deref", 2, {Checked});
  // What a forwarding argument conditionally knows is not used.
  CallArgument Guarded = forwards(0, 0);
  Guarded.addConditional(Mechanism::WebKitRefCounted);
  call("mid", "deref", 4, {Guarded});
  call("use", "mid", 3);
  EXPECT_EQ(charges(),
            (Charges{"call@2#0 [lifetime=1,cast=1] lifetime=lifetime-safety "
                     "fwd=0",
                     "call@3#0 [lifetime=1,cast=2]"}));
  EXPECT_EQ(unsafe(Cast, AtCall), 2u);
  EXPECT_EQ(unsafe(Lifetime, AtCall), 1u);
}

TEST_F(UnsafetyScoreAnalysisTest, ForwardingBetweenParameters) {
  exported("deref", Cast, 1, 0);
  // swap(a, b) { return deref(b); }
  call("swap", "deref", 2, {forwards(0, 1)});
  call("use", "swap", 3);
  EXPECT_EQ(charges(), (Charges{"call@3#1 [cast=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, EveryChainCounts) {
  exported("deref", Cast, 1, 0);
  // twice(p) { return deref(p) + deref(p); }
  call("twice", "deref", 2, {forwards(0, 0)});
  call("twice", "deref", 2, {forwards(0, 0)}).Ordinal = 1;
  // four(p) { return twice(p) + twice(p); }
  call("four", "twice", 3, {forwards(0, 0)});
  call("four", "twice", 4, {forwards(0, 0)});
  call("use", "twice", 5);
  call("use", "four", 6);
  EXPECT_EQ(charges(), (Charges{"call@5#0 [cast=2]", "call@6#0 [cast=4]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, Recursion) {
  // f(p) { *p; if (...) f(p); }
  exported("f", Cast, 1, 0);
  call("f", "f", 2, {forwards(0, 0)});
  call("use", "f", 3);
  // g(p) { h(p); }, h(p) { *p; g(p); }: g reaches *p through h.
  exported("h", Cast, 4, 0);
  call("g", "h", 5, {forwards(0, 0)});
  call("h", "g", 6, {forwards(0, 0)});
  call("use", "g", 7);
  EXPECT_EQ(charges(), (Charges{"call@3#0 [cast=1]", "call@7#0 [cast=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, RecursiveComponentIsOneInlinedBody) {
  exported("deref", Cast, 1, 0);
  exported("deref", Lifetime, 1, 0);
  // a(p) { deref(p); b(p); }, b(p) { if (p) deref(p); a(p); }: a component
  // whose two members reach deref. The edge from b decides Lifetime, so it
  // only brings the Cast export.
  call("a", "deref", 2, {forwards(0, 0)});
  call("a", "b", 3, {forwards(0, 0)});
  CallArgument Checked = forwards(0, 0);
  Checked.Lifetime = Mechanism::LifetimeSafety;
  call("b", "deref", 4, {Checked});
  call("b", "a", 5, {forwards(0, 0)});
  call("use", "a", 6);
  call("use", "b", 7);
  EXPECT_EQ(charges(),
            (Charges{"call@4#0 [lifetime=1,cast=1] lifetime=lifetime-safety "
                     "fwd=0",
                     "call@6#0 [lifetime=1,cast=2]",
                     "call@7#0 [lifetime=1,cast=2]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, RecursionLeavingByTwoChains) {
  exported("deref", Cast, 1, 0);
  // r(p) { deref(p); deref(p); r(p); }
  call("r", "deref", 2, {forwards(0, 0)});
  call("r", "deref", 3, {forwards(0, 0)});
  call("r", "r", 4, {forwards(0, 0)});
  call("use", "r", 5);
  EXPECT_EQ(charges(), (Charges{"call@5#0 [cast=2]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, SameCallInSeveralTranslationUnits) {
  // A static inline function in a header: one copy of the caller and of the
  // callee per translation unit, at the same locations.
  for (llvm::StringRef TU : {"1", "2"}) {
    std::string Callee = ("sderef." + TU).str();
    exported(Callee, Cast, 1, 0);
    exported(Callee, Lifetime, 1, 0);
    define(Callee, 50, FunctionVisibility::Internal);
    call(("scall." + TU).str(), Callee, 2);
  }
  EXPECT_EQ(charges(), (Charges{"call@2#0 [lifetime=1,cast=1]"}));
  // The copies call different entities, so the callee is left out.
  EXPECT_EQ(calleeOf("call@2#0 [lifetime=1,cast=1]"), std::nullopt);
}

TEST_F(UnsafetyScoreAnalysisTest, CopiesOfACallTakeTheWorseCount) {
  // The copies of a call in the translation units know different things,
  // and their callees export different counts: a discharged x5 and an
  // unsafe x1 make an unsafe x1, not x5.
  for (int I = 0; I < 5; ++I)
    exported("x.1", Lifetime, 1 + I, 0);
  exported("x.2", Lifetime, 1, 0);
  call("c.1", "x.1", 10, {known(0, Mechanism::LifetimeSafety)});
  call("c.2", "x.2", 10);
  EXPECT_EQ(charges(), (Charges{"call@10#0 [lifetime=1]"}));
}

//===----------------------------------------------------------------------===//
// Callers that are not all known
//===----------------------------------------------------------------------===//

TEST_F(UnsafetyScoreAnalysisTest, AddressTakenKeepsTheCalls) {
  exported("deref", Cast, 1, 0);
  call("a", "deref", 10);
  call("a", "deref", 11);
  addressTaken("b", "deref");
  define("deref", 50, FunctionVisibility::Internal);
  // The calls, and once for the unknown callers.
  EXPECT_EQ(charges(), (Charges{"call@10#0 [cast=1]", "call@11#0 [cast=1]",
                                "body-fallback@50#0 [cast=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, FallbackCopyHasEverythingAParameterReaches) {
  exported("deref", Cast, 1, 0);
  exported("deref", Lifetime, 1, 0);
  exported("mid", Bounds, 3, 0);
  exported("mid", Cast, 5, std::nullopt, ExportKind::Opaque);
  // mid(p) { p[1]; *p; ...; deref(p) }, whose address is taken: the copy
  // for its unknown callers has its caller-only exports, not the Null
  // obligations it checks itself.
  body("mid", Null, 6);
  CallArgument Checked = forwards(0, 0);
  Checked.Lifetime = Mechanism::LifetimeSafety;
  call("mid", "deref", 2, {Checked});
  addressTaken("a", "mid");
  define("mid", 50, FunctionVisibility::Internal);
  EXPECT_EQ(charges(),
            (Charges{"body:null@6",
                     "call@2#0 [lifetime=1,cast=1] lifetime=lifetime-safety "
                     "fwd=0",
                     "body-fallback@50 [cast=1]",
                     "body-fallback@50#0 [bounds=1,cast=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, CallsOfFallbackFunctionsAreCharged) {
  exported("deref", Cast, 1, 0);
  // escape(q) { deref(unknown()); deref(q); }, whose address is taken.
  call("escape", "deref", 2);
  call("escape", "deref", 3, {forwards(0, 0)});
  addressTaken("a", "escape");
  define("escape", 50, FunctionVisibility::Internal);
  EXPECT_EQ(charges(),
            (Charges{"call@2#0 [cast=1]", "body-fallback@50#0 [cast=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, ExternalFunctionsHaveAnApiCopy) {
  exported("api", Cast, 1, 0);
  define("api", 50, FunctionVisibility::External);
  call("use", "api", 10);
  EXPECT_EQ(charges(),
            (Charges{"call@10#0 [cast=1]", "api-fallback@50#0 [cast=1]"}));
  EXPECT_EQ(unsafe(Cast, AtCall), 1u);
  EXPECT_EQ(unsafe(Cast, ChargeOrigin::ApiFallback), 1u);
}

TEST_F(UnsafetyScoreAnalysisTest, UncallableFunctionsAreDead) {
  exported("internal", Cast, 1, 0);
  define("internal", 50, FunctionVisibility::Internal);
  exported("inline", Cast, 2, 0);
  define("inline", 51, FunctionVisibility::Discardable);
  // Recursion without callers from outside.
  exported("f", Cast, 3, 0);
  exported("g", Cast, 4, 0);
  call("f", "g", 5, {forwards(0, 0)});
  call("g", "f", 6, {forwards(0, 0)});
  // Its body obligations still count.
  body("internal", Overflow, 7);
  EXPECT_EQ(charges(), (Charges{"body:overflow@7"}));
}

TEST_F(UnsafetyScoreAnalysisTest, ExternalRecursionWithoutCallers) {
  exported("f", Cast, 1, 0);
  define("f", 50, FunctionVisibility::External);
  call("f", "f", 2, {forwards(0, 0)});
  EXPECT_EQ(charges(), (Charges{"api-fallback@50#0 [cast=1]"}));
}

//===----------------------------------------------------------------------===//
// Virtual and indirect calls
//===----------------------------------------------------------------------===//

TEST_F(UnsafetyScoreAnalysisTest, VirtualCallsChargeTheWorstMethod) {
  virtualMethod("Base::f");
  virtualMethod("Derived::f", {"Base::f"});
  virtualMethod("Other::f");
  exported("Base::f", Cast, 1, 0);
  exported("Derived::f", Lifetime, 2, 0);
  exported("Derived::f", Lifetime, 3, 0);
  exported("Other::f", Cast, 4, 0);
  call("use", "Base::f", 10, {}, CallKind::Virtual);
  // A method without overriders: a call of it.
  call("use", "Other::f", 11, {}, CallKind::Virtual);
  EXPECT_EQ(charges(),
            (Charges{"call@10#0 [lifetime=2]", "call@11#0 [cast=1]"}));
  EXPECT_EQ(calleeOf("call@10#0 [lifetime=2]"), entity("Base::f"));
  EXPECT_EQ(R.Charges[0].Override, entity("Derived::f"));
  EXPECT_EQ(R.Charges[1].Override, entity("Other::f"));
  // The method charged is named.
  EXPECT_TRUE(R.getEntity(entity("Derived::f")));
}

TEST_F(UnsafetyScoreAnalysisTest, VirtualCallsChargeTheWorstForwardedOrNot) {
  // B::get(p) { d(p); }, D::get(p) { d(p) + d(p); }: as if inlined, a call
  // of the family reaches D::get's two dereferences, forwarded or not.
  virtualMethod("B::get");
  virtualMethod("D::get", {"B::get"});
  exported("d", Cast, 1, 0);
  call("B::get", "d", 2, {forwards(0, 0)});
  call("D::get", "d", 3, {forwards(0, 0)});
  call("D::get", "d", 4, {forwards(0, 0)});
  call("use", "B::get", 10, {}, CallKind::Virtual);
  call("mid", "B::get", 11, {forwards(0, 0)}, CallKind::Virtual);
  call("use", "mid", 12);
  EXPECT_EQ(charges(), (Charges{"call@10#0 [cast=2]", "call@12#0 [cast=2]"}));
  EXPECT_EQ(R.Charges[0].Override, entity("D::get"));
}

TEST_F(UnsafetyScoreAnalysisTest, WorstMethodWhateverTheArguments) {
  // B::f(p) { *p; *p; *p; }, D::f(p) { (T *)p; }: B::f exports the most,
  // and every call is charged it, also one proving the lifetime of what it
  // passes.
  virtualMethod("B::f");
  virtualMethod("D::f", {"B::f"});
  for (unsigned Line : {1, 2, 3})
    exported("B::f", Lifetime, Line, 0);
  exported("D::f", Cast, 4, 0);
  call("a", "B::f", 10, {known(0, Mechanism::LifetimeSafety)},
       CallKind::Virtual);
  call("b", "B::f", 20, {}, CallKind::Virtual);
  EXPECT_EQ(charges(),
            (Charges{"call@10#0 [lifetime=3] lifetime=lifetime-safety",
                     "call@20#0 [lifetime=3]"}));
  EXPECT_EQ(R.Charges[0].Override, entity("B::f"));
  EXPECT_EQ(R.Charges[1].Override, entity("B::f"));
}

TEST_F(UnsafetyScoreAnalysisTest, TiesGoToTheFirstDefinition) {
  // As many obligations each, in categories weighed differently: the
  // method defined first is charged, not the first entity.
  entity("D::f");
  virtualMethod("B::f");
  virtualMethod("D::f", {"B::f"});
  define("D::f", 20, FunctionVisibility::Discardable);
  define("B::f", 10, FunctionVisibility::Discardable);
  exported("D::f", Bounds, 1, 0);
  exported("B::f", Lifetime, 2, 0);
  call("use", "B::f", 30, {}, CallKind::Virtual);
  EXPECT_EQ(charges(), (Charges{"call@30#0 [lifetime=1]"}));
  EXPECT_EQ(R.Charges[0].Override, entity("B::f"));
}

TEST_F(UnsafetyScoreAnalysisTest, TiesAtOneDefinitionGoToTheFirstEntity) {
  // Two specializations of a template: the same definition, the same code.
  virtualMethod("B::f");
  for (llvm::StringRef M : {"T<long>::f", "T<int>::f"}) {
    virtualMethod(M, {"B::f"});
    define(M, 20, FunctionVisibility::Discardable);
    exported(M, Cast, 1, 0);
  }
  call("use", "B::f", 30, {}, CallKind::Virtual);
  EXPECT_EQ(charges(), (Charges{"call@30#0 [cast=1]"}));
  EXPECT_EQ(R.Charges[0].Override,
            std::min(entity("T<int>::f"), entity("T<long>::f")));
}

TEST_F(UnsafetyScoreAnalysisTest, MethodsAreCostedWithoutTheirVirtualCalls) {
  // X::f(p) { g->h(p); } calls a family of three methods dereferencing p
  // once each, Y::f(p) { *p; *p; } dereferences it twice. The methods are
  // costed by what they export but through virtual calls, so Y::f (2) is
  // chosen over X::f (0, one through its call).
  virtualMethod("B::f");
  virtualMethod("X::f", {"B::f"});
  virtualMethod("Y::f", {"B::f"});
  virtualMethod("G::h");
  for (llvm::StringRef M : {"G1::h", "G2::h", "G3::h"}) {
    virtualMethod(M, {"G::h"});
    exported(M, Cast, 1, 0);
  }
  call("X::f", "G::h", 2, {forwards(0, 0)}, CallKind::Virtual);
  exported("Y::f", Cast, 3, 0);
  exported("Y::f", Cast, 4, 0);
  call("use", "B::f", 10, {}, CallKind::Virtual);
  EXPECT_EQ(charges(), (Charges{"call@10#0 [cast=2]"}));
  EXPECT_EQ(R.Charges[0].Override, entity("Y::f"));
}

TEST_F(UnsafetyScoreAnalysisTest, DecoratorsDoNotZeroTheirFamily) {
  // D::f(p) { inner->f(p); } forwards to its own family, C::f(p) indexes p
  // three times. Costed through its virtual call, the decorator would be
  // the worst, and then a cycle exporting nothing: every call of the family
  // would cost nothing. Costed without it, C::f is chosen, and the
  // decorator's call is charged C::f too.
  virtualMethod("B::f");
  virtualMethod("C::f", {"B::f"});
  virtualMethod("D::f", {"B::f"});
  for (unsigned Line : {1, 2, 3})
    exported("C::f", Bounds, Line, 0);
  call("D::f", "B::f", 4, {forwards(0, 0)}, CallKind::Virtual);
  call("use", "B::f", 10, {}, CallKind::Virtual);
  EXPECT_EQ(charges(), (Charges{"call@10#0 [bounds=3]"}));
  EXPECT_EQ(R.Charges[0].Override, entity("C::f"));
}

TEST_F(UnsafetyScoreAnalysisTest, RecursiveVirtualCallsChargeOneMethod) {
  // Composite::draw(p) { *p; for (c : children) c->draw(p); } may reach
  // either leaf, but, as every call of the family, its call is charged the
  // method chosen for the family: Leaf2::draw, which exports the most
  // (Composite::draw is costed without its virtual call). The call in use
  // does not get Composite's own dereference, nor the recursion: what
  // remains under-charged.
  virtualMethod("Shape::draw");
  virtualMethod("Composite::draw", {"Shape::draw"});
  virtualMethod("Leaf1::draw", {"Shape::draw"});
  virtualMethod("Leaf2::draw", {"Shape::draw"});
  exported("Composite::draw", Cast, 1, 0);
  exported("Leaf1::draw", Cast, 2, 0);
  exported("Leaf2::draw", Cast, 3, 0);
  exported("Leaf2::draw", Cast, 4, 0);
  call("Composite::draw", "Shape::draw", 5, {forwards(0, 0)},
       CallKind::Virtual);
  call("use", "Shape::draw", 10, {}, CallKind::Virtual);
  EXPECT_EQ(charges(), (Charges{"call@10#0 [cast=2]"}));
  EXPECT_EQ(R.Charges[0].Override, entity("Leaf2::draw"));
}

TEST_F(UnsafetyScoreAnalysisTest, ForwardedChoicesAreNotRevisited) {
  // E::f(p) stores p twice, N::f(p) indexes it; fwd(p) { b->f(p); }. E::f
  // exports the most and is charged, even where a caller passing static
  // storage decides its escapes (inline, N::f's index would cost): the
  // choice is an estimate.
  virtualMethod("B::f");
  virtualMethod("E::f", {"B::f"});
  virtualMethod("N::f", {"B::f"});
  exported("E::f", Escape, 1, 0);
  exported("E::f", Escape, 2, 0);
  exported("N::f", Bounds, 3, 0);
  call("fwd", "B::f", 10, {forwards(0, 0)}, CallKind::Virtual);
  CallArgument Static{0};
  Static.Escape = Mechanism::StaticStorage;
  call("use", "fwd", 20, {Static});
  EXPECT_EQ(charges(), (Charges{"call@20#0 [escape=2] escape=static-storage"}));
  EXPECT_EQ(unsafe(Escape, AtCall), 0u);
  EXPECT_EQ(unsafe(Bounds, AtCall), 0u);
}

TEST_F(UnsafetyScoreAnalysisTest, ForwardedChoicesThatHold) {
  // E::f(p) indexes and stores p, N::f(p) only indexes it: E::f is the
  // worst whatever the callers of fwd decide.
  virtualMethod("B::f");
  virtualMethod("E::f", {"B::f"});
  virtualMethod("N::f", {"B::f"});
  exported("E::f", Bounds, 1, 0);
  exported("E::f", Escape, 2, 0);
  exported("N::f", Bounds, 3, 0);
  call("fwd", "B::f", 10, {forwards(0, 0)}, CallKind::Virtual);
  CallArgument Static{0};
  Static.Escape = Mechanism::StaticStorage;
  call("use", "fwd", 20, {Static});
  call("use", "fwd", 30);
  EXPECT_EQ(charges(),
            (Charges{"call@20#0 [bounds=1,escape=1] escape=static-storage",
                     "call@30#0 [bounds=1,escape=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, ConditionalMechanismsDoNotChangeAChoice) {
  // B::f's two dereferences make it the worst; a guardian of what the call
  // passes may decide them where the WebKit rules are in force (the report
  // says), and B::f is charged all the same.
  virtualMethod("B::f");
  virtualMethod("D::f", {"B::f"});
  exported("B::f", Lifetime, 1, 0);
  exported("B::f", Lifetime, 2, 0);
  exported("D::f", Bounds, 3, 0);
  CallArgument Guarded{0};
  Guarded.addConditional(Mechanism::WebKitRefCounted);
  call("use", "B::f", 10, {Guarded}, CallKind::Virtual);
  EXPECT_EQ(charges(), (Charges{"call@10#0 [lifetime=2] ?webkit-ref-counted"}));
  EXPECT_EQ(R.Charges[0].Override, entity("B::f"));
}

TEST_F(UnsafetyScoreAnalysisTest, VirtualCallsWithoutDefinitionsAreIndirect) {
  // A pure virtual method without overriders; a method without a
  // VirtualMethod summary.
  virtualMethod("Pure::f", {}, /*Defined=*/false);
  exported("NoSummary::f", Cast, 1, 0);
  call("use", "Pure::f", 10, {}, CallKind::Virtual);
  call("use", "NoSummary::f", 11, {}, CallKind::Virtual);
  EXPECT_EQ(charges(), (Charges{"indirect-call@10", "indirect-call@11"}));
  EXPECT_EQ(calleeOf("indirect-call@11"), entity("NoSummary::f"));
}

TEST_F(UnsafetyScoreAnalysisTest, CallsReachingNoDefinitionChargeArguments) {
  // What an argument passes a callee that may not be known, as the call
  // records it in case the link unit does not define the callee.
  auto Passes = [](UnknownArgument K,
                   std::optional<unsigned> From = std::nullopt) {
    CallArgument A{0};
    A.IfUnknown = K;
    A.Forwards = From;
    return std::vector<CallArgument>{A};
  };
  const UnknownArgument Pointer = UnknownArgument::Pointer;
  // `ext` has no summary, `declared` one without a definition: charged a
  // Lifetime, a Bounds and an Escape obligation for a pointer (or a value
  // holding pointers, however many), an Escape one for a reference. A
  // pointer to static storage is still charged its bounds.
  call("use", "ext", 10, Passes(Pointer));
  summary("declared").Definition.reset();
  call("use", "declared", 15, Passes(Pointer));
  call("use", "ext", 16, Passes(UnknownArgument::Reference));
  std::vector<CallArgument> Static = Passes(Pointer);
  Static[0].Lifetime = Static[0].Escape = Mechanism::StaticStorage;
  call("use", "ext", 17, Static);
  // `lib` is defined: what it exports applies instead.
  exported("lib", Bounds, 1, 0);
  call("use", "lib", 20, Passes(Pointer));
  // A virtual call of a family without a definition is also an indirect
  // call; one of a family with a definition is the family's.
  virtualMethod("Pure::f", {}, /*Defined=*/false);
  call("use", "Pure::f", 30, Passes(Pointer), CallKind::Virtual);
  virtualMethod("Impl::g");
  call("use", "Impl::g", 35, Passes(Pointer), CallKind::Virtual);
  // helper(q) { ext(q); }: exported for helper's parameter, charged at its
  // calls as if inlined; field(s) { ext(s.p); }, as Opaque exports.
  call("helper", "ext", 40, Passes(Pointer, 0));
  call("top", "helper", 50);
  std::vector<CallArgument> Field = Passes(Pointer, 0);
  Field[0].ForwardsOpaque = true;
  call("field", "ext", 60, Field);
  call("top", "field", 70);
  call("top", "field", 71);
  EXPECT_EQ(charges(), (Charges{"call@10#0 [lifetime=1,bounds=1,escape=1]",
                                "call@15#0 [lifetime=1,bounds=1,escape=1]",
                                "call@16#0 [escape=1]",
                                "call@17#0 [lifetime=1,bounds=1,escape=1] "
                                "lifetime=static-storage escape=static-storage",
                                "call@20#0 [bounds=1]",
                                "call@30#0 [lifetime=1,bounds=1,escape=1]",
                                "call@50#0 [lifetime=1,bounds=1,escape=1]",
                                "call@70#0 [lifetime-opaque=1,bounds=1,"
                                "escape-opaque=1]",
                                "call@71#0 [lifetime-opaque=1,bounds=1,"
                                "escape-opaque=1]",
                                "indirect-call@30"}));
}

TEST_F(UnsafetyScoreAnalysisTest,
       AnnotationsOutsideTheLinkUnitWhereUnresolved) {
  // An escape a callee that may not be known may do, decided by the
  // callee's `noescape`, trusted unchecked.
  auto Trusting = [&](llvm::StringRef Fn, unsigned Line, llvm::StringRef Decl) {
    CallArgument A{0};
    A.IfUnknown = UnknownArgument::Reference;
    A.NoEscape = entity(Decl);
    summary(Fn).TrustedDeclarations.push_back(
        {entity(Decl), Decl.str(), false, {0, Line + 100, 6, 0}});
    return std::vector<CallArgument>{A};
  };
  // Credited where nothing defines `ext`; two callers see it declared in
  // two places, the first of which locates it.
  call("a", "ext", 10, Trusting("a", 10, "ext"));
  call("b", "ext", 5, Trusting("b", 5, "ext"));
  // `lib` is defined: what it exports applies (its own annotation is
  // checked, or not, as any of the link unit), and nothing is credited.
  exported("lib", Escape, 1, 0);
  call("a", "lib", 20, Trusting("a", 20, "lib"));
  // Trusting a declaration no summary locates decides nothing.
  body("a", Escape, 30, Mechanism::UncheckedAnnotation).Trusts =
      entity("nowhere");
  CallArgument Nowhere{0};
  Nowhere.IfUnknown = UnknownArgument::Reference;
  Nowhere.NoEscape = entity("nowhere");
  call("a", "ext", 40, {Nowhere});
  // A non-null result is listed as trusted, with a Null obligation at the
  // call, only where nothing defines the callee.
  call("a", "ext", 50).NonNullResult = entity("ext");
  call("a", "lib", 55).NonNullResult = entity("lib");
  EXPECT_EQ(
      charges(),
      (Charges{"body:escape@30", "body:null@50.4294967295=unchecked-annotation",
               "call@5#0 [escape=1] escape=unchecked-annotation",
               "call@10#0 [escape=1] escape=unchecked-annotation",
               "call@20#0 [escape=1]", "call@40#0 [escape=1]",
               "call@55#0 [escape=1]"}));
  const ChargedEntity *Ext = R.getEntity(entity("ext"));
  ASSERT_TRUE(Ext);
  EXPECT_EQ(Ext->Name, "ext");
  ASSERT_TRUE(Ext->TrustedAt);
  EXPECT_EQ(Ext->TrustedAt->Line, 105u);
  const ChargedEntity *Lib = R.getEntity(entity("lib"));
  ASSERT_TRUE(Lib);
  EXPECT_FALSE(Lib->TrustedAt);
  EXPECT_FALSE(R.getEntity(entity("nowhere")));
}

TEST_F(UnsafetyScoreAnalysisTest, MemberPointerTakesTheFamily) {
  virtualMethod("B::get");
  virtualMethod("D::get", {"B::get"});
  exported("D::get", Cast, 1, 0);
  define("D::get", 50, FunctionVisibility::Discardable);
  addressTaken("use", "B::get");
  EXPECT_EQ(charges(), (Charges{"body-fallback@50#0 [cast=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, IndirectCalls) {
  // What the callee may do with the arguments is charged as obligations of
  // the caller (see the extractor); the call itself is one record.
  call("use", std::nullopt, 10);
  call("use", std::nullopt, 11);
  body("use", Lifetime, 10);
  EXPECT_EQ(charges(), (Charges{"body:lifetime@10", "indirect-call@10",
                                "indirect-call@11"}));
}

//===----------------------------------------------------------------------===//
// Escapes
//===----------------------------------------------------------------------===//

TEST_F(UnsafetyScoreAnalysisTest, EscapesAreDecidedByStaticArguments) {
  // set(p) stores p in a global; what a call passes decides it if it only
  // points to static storage, not if it is a live local.
  exported("set", Escape, 1, 0);
  exported("set", Lifetime, 2, 0);
  CallArgument Static{0}, Live{0};
  Static.Escape = Mechanism::StaticStorage;
  Live.Lifetime = Mechanism::LifetimeSafety;
  call("a", "set", 10, {Static});
  call("b", "set", 20, {Live});
  EXPECT_EQ(
      charges(),
      (Charges{"call@10#0 [lifetime=1,escape=1] escape=static-storage",
               "call@20#0 [lifetime=1,escape=1] lifetime=lifetime-safety"}));
  EXPECT_EQ(unsafe(Escape, AtCall), 1u);
  EXPECT_EQ(unsafe(Lifetime, AtCall), 1u);
}

TEST_F(UnsafetyScoreAnalysisTest, EscapesAreForwardedLikeOtherExports) {
  // helper(p) forwards to set(p): its callers are charged the escape, as if
  // set were inlined, and one passing a string literal is not. An opaque
  // escape (a pointer below the outer level) is not decided by it.
  exported("set", Escape, 1, 0);
  exported("set", Escape, 2, 0, ExportKind::Opaque);
  call("helper", "set", 10, {forwards(0, 0)});
  CallArgument Static{0};
  Static.Escape = Mechanism::StaticStorage;
  call("a", "helper", 20, {Static});
  call("b", "helper", 30);
  EXPECT_EQ(charges(), (Charges{"call@20#0 [escape=1,escape-opaque=1] "
                                "escape=static-storage",
                                "call@30#0 [escape=1,escape-opaque=1]"}));
  EXPECT_EQ(unsafe(Escape, AtCall), 3u);
}

TEST_F(UnsafetyScoreAnalysisTest, EscapesIntoTheObjectAreDecidedByItsStorage) {
  constexpr unsigned This = ImplicitObjectParam;
  // S::set(p) { this->p = p; }: whether it escapes is up to where the object
  // is, whatever is stored.
  exported("set", Escape, 1, This, ExportKind::Into);
  // S::init() { set(unknown()); } forwards its `this`.
  call("init", "set", 10, {forwards(This, This)});
  // local() { S s; s.init(); } global() { g.init(); }
  CallArgument Own{This};
  Own.Into = Mechanism::OwnStorage;
  call("local", "init", 20, {Own});
  call("global", "init", 30);
  // ref(S &s) { s.set(unknown()); } forwards the object its parameter
  // designates; b() { S s; ref(s); } c() { ref(g); }
  call("ref", "set", 40, {forwards(This, 0)});
  CallArgument OwnArgument{0};
  OwnArgument.Into = Mechanism::OwnStorage;
  call("b", "ref", 50, {OwnArgument});
  call("c", "ref", 60);
  EXPECT_EQ(charges(),
            (Charges{"call@20#4294967295 [escape-into=1] into=own-storage",
                     "call@30#4294967295 [escape-into=1]",
                     "call@50#0 [escape-into=1] into=own-storage",
                     "call@60#0 [escape-into=1]"}));
  EXPECT_EQ(unsafe(Escape, AtCall), 2u);
}

TEST_F(UnsafetyScoreAnalysisTest, CheckedNoEscapeKeepsEscapesInTheBody) {
  auto Annotate = [&](llvm::StringRef Fn, unsigned Param, bool Trusted,
                      llvm::StringRef Reason = "") {
    summary(Fn).Definition->Annotations.push_back(
        {AnnotationKind::NoEscape, Param, Trusted, Reason.str()});
  };
  // checked(noescape p, q), unchecked(noescape p) and fired(noescape p)
  // store p; checked also stores what it computes from p and q.
  exported("checked", Escape, 1, 0);
  exported("checked", Escape, 2, std::nullopt, ExportKind::Opaque, {0, 1});
  exported("checked", Lifetime, 3, 0);
  Annotate("checked", 0, true);
  exported("unchecked", Escape, 4, 0);
  Annotate("unchecked", 0, false, "disabled");
  exported("fired", Escape, 5, 0);
  Annotate("fired", 0, false, "fired");
  for (llvm::StringRef Callee : {"checked", "unchecked", "fired"})
    call("use", Callee, 10 + Callee.size());
  // The promise kept, the escape of p itself is the body's; what is
  // computed from p and q (an Opaque export) is not what the annotation
  // covers, and the dereference is exported as before. The others' callers
  // are charged.
  EXPECT_EQ(charges(),
            (Charges{"body:escape@1", "call@15#0 [escape=1]",
                     "call@17 [escape-opaque=1]", "call@17#0 [lifetime=1]",
                     "call@19#0 [escape=1]"}));
  ASSERT_EQ(R.Annotations.size(), 3u);
  EXPECT_EQ(R.Annotations[0].Function, entity("checked"));
  EXPECT_FALSE(R.Annotations[1].Annotation.Trusted);
  EXPECT_EQ(R.Annotations[1].Annotation.Reason, "disabled");
  EXPECT_NE(R.getEntity(entity("fired")), nullptr);
}

TEST_F(UnsafetyScoreAnalysisTest, CheckedNoEscapeKeepsEscapesOfItsCallees) {
  CheckedAnnotation A;
  // defined(noescape p) { keep(p); }, keep storing its parameter and
  // dereferencing it; undefined(noescape p) { unknown(p); }, whose call
  // records that it passes a pointer, in case unknown has no definition.
  for (llvm::StringRef Fn : {"defined", "undefined"})
    summary(Fn).Definition->Annotations.push_back(A);
  exported("keep", Escape, 1, 0);
  exported("keep", Lifetime, 2, 0);
  call("defined", "keep", 10, {forwards(0, 0)});
  CallArgument Unknown = forwards(0, 0);
  Unknown.IfUnknown = UnknownArgument::Pointer;
  call("undefined", "unknown", 20, {Unknown});
  for (llvm::StringRef Fn : {"defined", "undefined"})
    for (unsigned I = 0; I < 2; ++I)
      call("use", Fn, Fn.size() * 10 + I);
  // Either way the escape is charged once, in the function trusting its
  // parameter (at its call of keep or of unknown); the dereference (and the
  // indexing unknown may do) is still its callers'.
  EXPECT_EQ(charges(),
            (Charges{"call@10#0 [escape=1]", "call@20#0 [escape=1]",
                     "call@70#0 [lifetime=1]", "call@71#0 [lifetime=1]",
                     "call@90#0 [lifetime=1,bounds=1]",
                     "call@91#0 [lifetime=1,bounds=1]"}));
  EXPECT_EQ(unsafe(Escape, AtCall) + unsafe(Escape, ChargeOrigin::Body), 2u);
}

TEST(UnsafetyScoreResultTest, AnnotationsOfCopiesMerge) {
  // The copies are the same code: trusted in any is trusted (an
  // Objective-C++ translation unit never runs the analysis); otherwise the
  // smaller reason, whatever the order.
  EntityIdTable Ids;
  EntityId File = Ids.getId(EntityName("file", "", {}));
  auto Merge = [&](CheckedAnnotation A, CheckedAnnotation B) {
    UnsafetyScoreEntitySummary Into, From;
    Into.Files = From.Files = {File};
    Into.Definition.emplace();
    From.Definition.emplace();
    Into.Definition->Annotations = {A};
    From.Definition->Annotations = {B};
    mergeSummaries(Into, From);
    EXPECT_EQ(Into.Definition->Annotations.size(), 1u);
    return Into.Definition->Annotations.front();
  };
  CheckedAnnotation Trusted{AnnotationKind::NoEscape, 0};
  CheckedAnnotation Disabled{AnnotationKind::NoEscape, 0, false, "disabled"};
  CheckedAnnotation Fired{AnnotationKind::NoEscape, 0, false, "fired"};
  EXPECT_EQ(Merge(Trusted, Disabled), Trusted);
  EXPECT_EQ(Merge(Fired, Trusted), Trusted);
  EXPECT_EQ(Merge(Fired, Disabled), Disabled);
  EXPECT_EQ(Merge(Disabled, Fired), Disabled);
}

TEST_F(UnsafetyScoreAnalysisTest, DeepChainIsLinear) {
  // f0 calls f1 ... calls fN, each exporting one dereference and forwarding
  // its parameter: the call of f0 is charged N + 1 dereferences, from one row
  // per depth rather than a quadratic table of items.
  constexpr unsigned N = 2000;
  for (unsigned I = 0; I <= N; ++I) {
    std::string F = "f" + std::to_string(I);
    exported(F, Lifetime, 10 + I, 0);
    if (I < N)
      call(F, "f" + std::to_string(I + 1), 10 + I, {forwards(0, 0)});
  }
  call("use", "f0", 5);
  Charges C = charges();
  ASSERT_EQ(C.size(), 1u);
  EXPECT_EQ(C[0], "call@5#0 [lifetime=" + std::to_string(N + 1) + "]");
}

//===----------------------------------------------------------------------===//
// Owners
//===----------------------------------------------------------------------===//

TEST_F(UnsafetyScoreAnalysisTest, ChargesInCodeRecordEveryCopyOfTheCode) {
  // Two instantiations share an obligation and a call; one has another.
  for (llvm::StringRef Fn : {"t<int>", "t<long>"}) {
    body(Fn, Overflow, 1);
    call(Fn, std::nullopt, 2);
  }
  body("t<int>", Overflow, 3);
  body("u", Overflow, 4);
  exported("deref", Cast, 9, 0);
  call("u", "deref", 5);
  define("deref", 9, FunctionVisibility::External);
  EXPECT_EQ(charges(),
            (Charges{"body:overflow@1", "body:overflow@3", "body:overflow@4",
                     "call@5#0 [cast=1]", "api-fallback@9#0 [cast=1]",
                     "indirect-call@2"}));
  auto OwnersOf = [&](size_t I) {
    std::vector<EntityId> None;
    return R.Charges[I].Owners ? R.Owners[*R.Charges[I].Owners] : None;
  };
  std::vector<EntityId> Both = {entity("t<int>"), entity("t<long>")};
  llvm::sort(Both);
  EXPECT_EQ(OwnersOf(0), Both);
  EXPECT_EQ(OwnersOf(5), Both);
  EXPECT_EQ(R.Charges[0].Owners, R.Charges[5].Owners);
  EXPECT_EQ(OwnersOf(1), std::vector<EntityId>{entity("t<int>")});
  EXPECT_EQ(OwnersOf(2), std::vector<EntityId>{entity("u")});
  EXPECT_EQ(OwnersOf(3), std::vector<EntityId>{entity("u")});
  // A fallback is the function's own: its callee says which.
  EXPECT_FALSE(R.Charges[4].Owners);
  // The sets are shared, sorted and unique.
  EXPECT_EQ(R.Owners.size(), 3u);
  EXPECT_TRUE(llvm::is_sorted(R.Owners));
}

//===----------------------------------------------------------------------===//
// Attribution
//===----------------------------------------------------------------------===//

TEST_F(UnsafetyScoreAnalysisTest, CallsNameTheirCallee) {
  // trusted(p) { *p; adopt(p); }, adopt(p) { *p; } with a Lifetime export.
  exported("trusted", Cast, 1, 0);
  call("trusted", "adopt", 2, {forwards(0, 0)});
  exported("adopt", Cast, 3, 0);
  exported("adopt", Lifetime, 3, 0);
  call("use", "trusted", 5);
  call("use", "adopt", 6);
  EXPECT_EQ(charges(), (Charges{"call@5#0 [lifetime=1,cast=2]",
                                "call@6#0 [lifetime=1,cast=1]"}));
  // What trusted forwards to adopt is charged with the call of trusted.
  EXPECT_EQ(R.Charges[0].Callee, entity("trusted"));
  EXPECT_EQ(R.Charges[1].Callee, entity("adopt"));
  // The entities, which reports name from their USRs, in their files.
  ASSERT_TRUE(R.getEntity(entity("trusted")));
  EXPECT_EQ(R.getEntity(entity("trusted"))->Name, "");
  EXPECT_EQ(R.getEntity(entity("trusted"))->File, 0u);
  EXPECT_TRUE(R.getEntity(entity("use")));
}

TEST_F(UnsafetyScoreAnalysisTest, NoParamExportsAreTheForwardingCallers) {
  // helper(a, b, c) { return *(c ? a : b); } depends on two parameters;
  // wrap(a, b, c) { return helper(a, b, c); } is called twice. As if helper
  // were inlined, it is charged at each call of wrap.
  exported("helper", Lifetime, 1, std::nullopt, ExportKind::Opaque);
  call("wrap", "helper", 2, {forwards(0, 0), forwards(1, 1)});
  call("u1", "wrap", 10);
  call("u2", "wrap", 11);
  EXPECT_EQ(charges(), (Charges{"call@10 [lifetime-opaque=1]",
                                "call@11 [lifetime-opaque=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, NoParamExportsStayWhereNothingTheyNeedIs) {
  // h(a, b, u) { return *(cond() ? a : b) + (u != 0); }
  // w(p) { int z, y; return h(&z, &y, p); }, called by x1, x2 and x3.
  // w forwards p, but not to what the dereference depends on: as if h were
  // inlined, it is charged once, at the call in w.
  exported("h", Lifetime, 1, std::nullopt, ExportKind::Opaque, {0, 1});
  call("w", "h", 2, {forwards(2, 0)});
  for (llvm::StringRef X : {"x1", "x2", "x3"}) {
    call(X, "w", 10, {forwards(0, 0)});
    define(X, 20, FunctionVisibility::External);
  }
  EXPECT_EQ(charges(), (Charges{"call@2 [lifetime-opaque=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, NoParamExportsTakeTheForwardedParameters) {
  // h(a, b, c) { return *(c ? a : b); }  w(p, q) { return h(p, 0, q); }
  // v(r, s) { return w(s, r); }: what h depends on is p in w, s in v, which
  // the calls of v decide: u(t) { v(t, 0); v(0, t); }, an external function,
  // is charged it at the first call, and its callers at the second.
  exported("h", Lifetime, 1, std::nullopt, ExportKind::Opaque, {0, 1});
  call("w", "h", 2, {forwards(0, 0), forwards(2, 1)});
  call("v", "w", 3, {forwards(0, 1), forwards(1, 0)});
  call("u", "v", 10, {forwards(0, 0)});
  call("u", "v", 11, {forwards(1, 0)});
  define("u", 50, FunctionVisibility::External);
  EXPECT_EQ(charges(), (Charges{"call@10 [lifetime-opaque=1]",
                                "api-fallback@50 [lifetime-opaque=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, NoParamExportsOfTheObject) {
  // T::m() { h(this, ...); }: the caller's `this` only takes the exports
  // that isExportedForObject.
  exported("h", Lifetime, 1, std::nullopt, ExportKind::Opaque, {0, 1});
  exported("h", Cast, 2, std::nullopt, ExportKind::Opaque, {0, 1});
  call("m", "h", 3, {forwards(0, ImplicitObjectParam)});
  call("use", "m", 10);
  EXPECT_EQ(charges(),
            (Charges{"call@3 [lifetime-opaque=1]", "call@10 [cast=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, NoParamExportsOfRecursiveFunctions) {
  // f(a, b) { *(c ? a : b); f(a, b); g(b, a); }  g(a, b) { f(a, b); }
  // The recursive call forwards what f has already; the call of g, in the
  // same cycle, is charged what g exports.
  exported("f", Lifetime, 1, std::nullopt, ExportKind::Opaque, {0, 1});
  call("f", "f", 2, {forwards(0, 0), forwards(1, 1)});
  call("f", "g", 3, {forwards(0, 1), forwards(1, 0)});
  exported("g", Cast, 4, std::nullopt, ExportKind::Opaque, {0, 1});
  call("g", "f", 5, {forwards(0, 0), forwards(1, 1)});
  call("use", "f", 10, {forwards(0, 0)});
  call("use", "f", 11);
  EXPECT_EQ(charges(), (Charges{"call@3 [cast=1]", "call@5 [lifetime-opaque=1]",
                                "call@11 [lifetime-opaque=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, CopiesOfACallForwardingDifferently) {
  // Copies of a call, one forwarding the parameter of its caller (and
  // deciding the lifetime of what it passes), one not, whose callees export
  // different counts: everything is charged, by the larger count.
  for (int I = 0; I < 5; ++I)
    exported("x.1", Cast, 1 + I, 0);
  exported("x.2", Cast, 1, 0);
  CallArgument Forwarding = forwards(0, 0);
  Forwarding.Lifetime = Mechanism::LifetimeSafety;
  call("c.1", "x.1", 10, {Forwarding});
  call("c.2", "x.2", 10);
  EXPECT_EQ(charges(), (Charges{"call@10#0 [cast=5]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, FallbacksOfFunctionsAtOneLocation) {
  // Two specializations of a template, defined at the same location, whose
  // addresses are taken: the unknown callers of each are charged.
  exported("read<int>", Cast, 1, 0);
  exported("read<double>", Cast, 1, 0);
  define("read<int>", 50, FunctionVisibility::Discardable);
  define("read<double>", 50, FunctionVisibility::Discardable);
  addressTaken("use", "read<int>");
  addressTaken("use", "read<double>");
  EXPECT_EQ(charges(), (Charges{"body-fallback@50#0 [cast=1]",
                                "body-fallback@50#0 [cast=1]"}));
  EXPECT_NE(R.Charges[0].Callee, R.Charges[1].Callee);
}

TEST_F(UnsafetyScoreAnalysisTest, FallbackWithoutDefinition) {
  // A function without a definition is charged in the first by path of the
  // files its summary refers to; it has no file of its own.
  exported("f", Cast, 1, 0);
  summary("f").Definition.reset();
  summary("f").Files.push_back(file("a.cpp"));
  charges();
  ASSERT_EQ(R.Charges.size(), 1u);
  EXPECT_EQ(R.Charges[0].Origin, ChargeOrigin::ApiFallback);
  EXPECT_EQ(R.Files[R.Charges[0].At.File], "a.cpp");
  ASSERT_TRUE(R.getEntity(entity("f")));
  EXPECT_FALSE(R.getEntity(entity("f"))->File);
}

TEST_F(UnsafetyScoreAnalysisTest, FilesAreNotContributors) {
  exported("f", Cast, 1, 0);
  file("unused.h");
  call("g", "f", 10, {known(0)});
  charges();
  // Only the files contributors refer to, and no file entity is named.
  EXPECT_EQ(R.Files, std::vector<std::string>{"f.cpp"});
  for (const ChargedEntity &E : R.Entities)
    EXPECT_TRUE(E.Id == entity("f") || E.Id == entity("g"));
}

TEST_F(UnsafetyScoreAnalysisTest, CopiesInSeveralFilesAreLocatedByPath) {
  // Copies of f merged from "z.h" (the summary's file 1) and "a.h" (file 2):
  // where it is defined (and so its file, and where its annotations are) is
  // the first by path, a.h, whichever file the merged summary has first.
  exported("f", Cast, 1, 0);
  UnsafetyScoreEntitySummary &F = summary("f");
  F.Files.push_back(file("z.h"));
  F.Files.push_back(file("a.h"));
  F.Definition->setLocation({1, 5, 1, 0});
  F.Definition->Vis = FunctionVisibility::External;
  F.Definition->Elsewhere = {{2, 9, 1, 0}};
  F.Definition->Annotations.push_back({});
  charges();
  ASSERT_EQ(R.Files, (std::vector<std::string>{"a.h", "f.cpp", "z.h"}));
  ASSERT_EQ(R.Charges.size(), 1u);
  EXPECT_EQ(R.Charges[0].Origin, ChargeOrigin::ApiFallback);
  EXPECT_EQ(R.Charges[0].At, (ChargeLocation{0, 9, 1, 0, 0}));
  ASSERT_TRUE(R.getEntity(entity("f")));
  EXPECT_EQ(R.getEntity(entity("f"))->File, 0u);
  ASSERT_EQ(R.Annotations.size(), 1u);
  EXPECT_EQ(R.Annotations[0].At, (DeclarationLocation{0, 9, 1, 0}));
}

TEST_F(UnsafetyScoreAnalysisTest, FileWithoutPath) {
  exported("f", Cast, 1, 0);
  summary("f").Files.push_back(entity(getFileEntityUSR("z.cpp")));
  AnalysisDriver Driver(std::move(LU));
  auto Suite = Driver.run<UnsafetyScoreResult>();
  ASSERT_FALSE(Suite);
  EXPECT_NE(llvm::toString(Suite.takeError()).find("whose entity has no path"),
            std::string::npos);
}

TEST_F(UnsafetyScoreAnalysisTest, VirtualCallsOfDeclaredFamiliesAreIndirect) {
  // A pure virtual method whose default argument gives it a summary.
  virtualMethod("Pure::f", {}, /*Defined=*/false);
  exported("Pure::f", Cast, 1, 0);
  summary("Pure::f").Definition.reset();
  call("use", "Pure::f", 10, {}, CallKind::Virtual);
  // Its exports are charged once, as for any external function.
  EXPECT_EQ(charges(),
            (Charges{"api-fallback@0:0#0 [cast=1]", "indirect-call@10"}));
}

TEST_F(UnsafetyScoreAnalysisTest, EveryChainOfForwardingCallsCounts) {
  // deref(p) { *p; *p; }  twice(p) { (T *)p; deref(p) + deref(p); }
  exported("deref", Lifetime, 1, 0);
  exported("deref", Lifetime, 2, 0);
  call("twice", "deref", 3, {forwards(0, 0)});
  call("twice", "deref", 3, {forwards(0, 0)}).Ordinal = 1;
  exported("twice", Cast, 4, 0);
  call("use", "twice", 10);
  EXPECT_EQ(charges(), (Charges{"call@10#0 [lifetime=4,cast=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, ExportCountsOfSummaryFiles) {
  // What a summary file counts (ExportedFor, ExportedForSeveral) is
  // charged as located exports are, and adds to them.
  exported("deref", Lifetime, 1, 0);
  summary("deref").ExportedFor[0][ExportCounts::LifetimeArgument] = 2;
  summary("deref").ExportedFor[0][ExportCounts::Cast] = 1;
  summary("deref").ExportedForSeveral[{0, 1}][ExportCounts::LifetimeOpaque] = 1;
  call("use", "deref", 10);
  EXPECT_EQ(charges(), (Charges{"call@10 [lifetime-opaque=1]",
                                "call@10#0 [lifetime=3,cast=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, CopiesTakeTheLargerCountOfEachSlot) {
  // template <class T> void t() { T::f(unknown()); }, instantiated for A,
  // whose f dereferences its parameter once and casts it twice, and for B,
  // whose f dereferences it twice and casts it once: the merged call is
  // charged B's two Lifetime obligations and A's two Cast ones.
  exported("A::f", Lifetime, 1, 0);
  exported("A::f", Cast, 2, 0);
  exported("A::f", Cast, 3, 0);
  exported("B::f", Lifetime, 4, 0);
  exported("B::f", Lifetime, 5, 0);
  exported("B::f", Cast, 6, 0);
  call("t<A>", "A::f", 10);
  call("t<B>", "B::f", 10);
  EXPECT_EQ(charges(), (Charges{"call@10#0 [lifetime=2,cast=2]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, CopiesTakeTheWorseCount) {
  // As above, but B's copy decides the lifetime of what it passes: the
  // Lifetime count is that of A's copy, which is decided worse.
  exported("A::f", Lifetime, 1, 0);
  exported("A::f", Cast, 2, 0);
  exported("A::f", Cast, 3, 0);
  exported("B::f", Lifetime, 4, 0);
  exported("B::f", Lifetime, 5, 0);
  exported("B::f", Cast, 6, 0);
  call("t<A>", "A::f", 10);
  call("t<B>", "B::f", 10, {known(0, Mechanism::LifetimeSafety)});
  EXPECT_EQ(charges(), (Charges{"call@10#0 [lifetime=1,cast=2]"}));
}

//===----------------------------------------------------------------------===//
// Metric-only summaries
//===----------------------------------------------------------------------===//

class UnsafetyScoreMetricTest : public UnsafetyScoreAnalysisTest {
protected:
  /// Records a translation unit, metric-only or not, under \p Marker.
  void translationUnit(llvm::StringRef Marker, bool MetricOnly) {
    auto S = std::make_unique<UnsafetyScoreEntitySummary>();
    S->TranslationUnit.emplace();
    S->TranslationUnit->MetricOnly = MetricOnly;
    getData(*LU)[UnsafetyScoreEntitySummary::summaryName()][entity(Marker)] =
        std::move(S);
  }

  /// Makes \p Fn a metric-only summary of the code \p Group, its body
  /// counting \p N obligations of \p Cat decided by \p By.
  void tally(llvm::StringRef Fn, std::optional<llvm::StringRef> Group,
             ObligationCategory Cat, uint64_t N,
             Mechanism By = Mechanism::None) {
    UnsafetyScoreEntitySummary &S = summary(Fn);
    S.Definition->Line = S.Definition->Column = 0;
    if (Group)
      S.Group = entity(*Group);
    S.Tally.push_back({Cat, By, {}, std::nullopt, std::nullopt, N});
  }

  /// Adds to \p Caller its call number \p Ordinal of \p Callee, unlocated.
  void unlocatedCall(llvm::StringRef Caller, llvm::StringRef Callee,
                     unsigned Ordinal) {
    CallSite &C = call(Caller, Callee, 0);
    C.Column = 0;
    C.Ordinal = Ordinal;
  }

  uint64_t total(ObligationCategory Cat, ChargeOrigin Origin) const {
    uint64_t Total = 0;
    for (const ChargedObligation &C : R.Charges)
      if (C.Origin == Origin)
        R.forEachPart(C, [&](const ChargePart &P) {
          if (P.Category == Cat)
            Total += P.Count;
        });
    return Total;
  }
};

TEST_F(UnsafetyScoreMetricTest, CodeIsCountedOnceWithTheLargerCounts) {
  // Three instantiations of a template: each count is the largest, however
  // many instantiations there are; f, code of its own, adds up.
  translationUnit("tu", true);
  tally("t<int>", "t", Null, 2);
  tally("t<int>", "t", Overflow, 1);
  tally("t<long>", "t", Null, 1);
  tally("t<long>", "t", Overflow, 3);
  tally("t<char>", "t", Null, 1, Mechanism::KnownNonNull);
  tally("f", std::nullopt, Null, 4);
  charges();
  EXPECT_TRUE(R.MetricOnly);
  EXPECT_EQ(unsafe(Null, ChargeOrigin::Body), 6u);
  EXPECT_EQ(unsafe(Overflow, ChargeOrigin::Body), 3u);
  // An instantiation deciding what another does not adds to the count.
  EXPECT_EQ(total(Null, ChargeOrigin::Body), 7u);
  // Owned by the instantiations that have them.
  for (const ChargedObligation &C : R.Charges)
    if (C.Category == Overflow)
      EXPECT_EQ(R.Owners[*C.Owners].size(), 2u);
}

TEST_F(UnsafetyScoreMetricTest, CallsOfOneCodeAtOnePositionAreOneCall) {
  translationUnit("tu", true);
  exported("deref", Lifetime, 1, 0);
  for (llvm::StringRef Fn : {"t<int>", "t<long>"}) {
    tally(Fn, "t", Null, 1);
    unlocatedCall(Fn, "deref", 0);
  }
  // Another function's call is its own.
  tally("f", std::nullopt, Null, 1);
  unlocatedCall("f", "deref", 0);
  charges();
  EXPECT_EQ(unsafe(Lifetime, AtCall), 2u);
}

TEST_F(UnsafetyScoreMetricTest, NoEscapeTalliesAreChargedWhenTrusted) {
  translationUnit("tu", true);
  for (llvm::StringRef Fn : {"trusted", "untrusted"}) {
    tally(Fn, std::nullopt, Null, 1);
    summary(Fn).Tally.push_back(
        {Escape, Mechanism::Exported, {}, std::nullopt, 0u, 2});
    CheckedAnnotation A;
    A.Trusted = Fn == "trusted";
    summary(Fn).Definition->Annotations.push_back(A);
    summary(Fn).Definition->Vis = FunctionVisibility::External;
  }
  charges();
  EXPECT_EQ(unsafe(Escape, ChargeOrigin::Body), 2u);
  EXPECT_EQ(total(Escape, ChargeOrigin::ApiFallback), 2u);
}

TEST_F(UnsafetyScoreMetricTest, MixedLinkUnitsAreRejected) {
  translationUnit("full", false);
  translationUnit("metric", true);
  tally("f", std::nullopt, Null, 1);
  AnalysisDriver Driver(std::move(LU));
  auto Suite = Driver.run<UnsafetyScoreResult>();
  ASSERT_FALSE(static_cast<bool>(Suite));
  EXPECT_NE(llvm::toString(Suite.takeError())
                .find("mixes 1 translation units whose UnsafetyScore "
                      "summaries are metric-only"),
            std::string::npos);
}

TEST_F(UnsafetyScoreMetricTest, MakeMetricOnly) {
  UnsafetyScoreEntitySummary S;
  S.Files = {entity("e0"), entity("e1"), entity("e2")};
  FunctionDefinition D;
  D.File = 1;
  D.Line = 10;
  D.Column = 3;
  S.Definition = D;
  for (unsigned Line : {11, 12, 13}) {
    Obligation O{ObligationCategory::Null, 2, Line, 5};
    S.Obligations.push_back(O);
  }
  Obligation Known{ObligationCategory::Null, 1, 14, 5};
  Known.By = Mechanism::KnownNonNull;
  S.Obligations.push_back(Known);
  Obligation Exported{ObligationCategory::Lifetime, 1, 15, 5};
  Exported.By = Mechanism::Exported;
  Exported.Param = 0;
  S.Obligations.push_back(Exported);
  S.Calls.push_back({CallKind::Direct, entity("e9"), 2, 16, 1, 4});
  EXPECT_EQ(makeMetricOnly(S), (std::vector<unsigned>{1}));
  EXPECT_TRUE(S.Obligations.empty());
  EXPECT_EQ(S.Files, (std::vector<EntityId>{entity("e1")}));
  EXPECT_EQ(
      S.Tally,
      (std::vector<ObligationTally>{
          {ObligationCategory::Null, Mechanism::None, {}, {}, {}, 3},
          {ObligationCategory::Null, Mechanism::KnownNonNull, {}, {}, {}, 1}}));
  EXPECT_EQ(S.ExportedFor[0][ExportCounts::LifetimeArgument], 1u);
  EXPECT_EQ(S.Definition->getLocation(), (DeclarationLocation{0, 0, 0, 0}));
  ASSERT_EQ(S.Calls.size(), 1u);
  EXPECT_EQ(std::tie(S.Calls[0].File, S.Calls[0].Line, S.Calls[0].Ordinal),
            std::make_tuple(0u, 0u, 4u));
}

TEST_F(UnsafetyScoreMetricTest, MergeTakesTheLargerCounts) {
  UnsafetyScoreEntitySummary A, B;
  A.Tally = {{ObligationCategory::Null, Mechanism::None, {}, {}, {}, 3},
             {ObligationCategory::Overflow, Mechanism::None, {}, {}, {}, 1}};
  B.Tally = {{ObligationCategory::Null, Mechanism::None, {}, {}, {}, 2},
             {ObligationCategory::Overflow, Mechanism::None, {}, {}, {}, 4}};
  // Calls of copies merge by position whatever file each copy put them in.
  A.Files = {entity("e0"), entity("e1")};
  B.Files = {entity("e1")};
  A.Calls.push_back({CallKind::Direct, entity("e9"), 1, 0, 0, 0});
  B.Calls.push_back({CallKind::Direct, entity("e9"), 0, 0, 0, 0});
  mergeSummaries(A, B);
  EXPECT_EQ(
      A.Tally,
      (std::vector<ObligationTally>{
          {ObligationCategory::Null, Mechanism::None, {}, {}, {}, 3},
          {ObligationCategory::Overflow, Mechanism::None, {}, {}, {}, 4}}));
  EXPECT_EQ(A.Calls.size(), 1u);
}

} // namespace
