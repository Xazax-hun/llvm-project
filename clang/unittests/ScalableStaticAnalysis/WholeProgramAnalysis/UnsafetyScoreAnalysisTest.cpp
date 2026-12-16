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
  /// defined at line 900 + n (the n-th summary), Discardable unless set, that
  /// the lifetime safety analysis vouches for.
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
      Def.LifetimeVouched = true;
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

  /// Adds to \p Fn an obligation at \p Line exported for \p Param.
  void exported(llvm::StringRef Fn, ObligationCategory Cat, unsigned Line,
                unsigned Param, ExportKind Kind = ExportKind::Argument) {
    Obligation O{Cat, 0, Line, 1};
    O.By = Mechanism::Exported;
    O.Export = Kind;
    O.Param = Param;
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

  /// \returns the names of the roots of the slot \p Slot (an index in
  /// RootedSlots) of the charge \p Charge, sorted, once charges() ran.
  std::vector<std::string> rootsOf(unsigned Charge, unsigned Slot) const {
    std::vector<std::string> Names;
    if (std::optional<unsigned> Set = R.Charges[Charge].Roots[Slot])
      for (EntityId Id : R.Owners[*Set])
        for (const auto &[Name, E] : Entities)
          if (E == Id)
            Names.push_back(Name);
    llvm::sort(Names);
    return Names;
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
  addConditionalVerdict(body("t<int>", Null, 4).Conditional,
                        Mechanism::WebKitRefCounted);
  body("t<long>", Null, 4, Mechanism::KnownNonNull);
  EXPECT_EQ(charges(), (Charges{"body:overflow@1", "body:null@2",
                                "body:lifetime@3=lifetime-safety",
                                "body:null@4?webkit-ref-counted"}));
}

TEST_F(UnsafetyScoreAnalysisTest, ReportedUsesSayWhichReport) {
  // A use the lifetime safety analysis reports, in two instantiations, one
  // of which sees it dangling: as within a function, dangling wins.
  body("t<int>", Lifetime, 1).Reported = ReportedUse::Invalidated;
  body("t<long>", Lifetime, 1).Reported = ReportedUse::Dangling;
  body("t<int>", Lifetime, 2).Reported = ReportedUse::Dangling;
  body("t<int>", Lifetime, 3);
  // The copy whose verdict is kept says which report it is: an unsafe
  // dangling use and an invalidation by a `NODELETE` call, trusted...
  body("t<int>", Lifetime, 4).Reported = ReportedUse::Dangling;
  body("t<long>", Lifetime, 4, Mechanism::UncheckedAnnotation).Reported =
      ReportedUse::Invalidated;
  // ... an unsafe invalidated use and one credited where it dangles ...
  body("t<int>", Lifetime, 5).Reported = ReportedUse::Invalidated;
  body("t<long>", Lifetime, 5, Mechanism::UncheckedAnnotation).Reported =
      ReportedUse::Dangling;
  // ... and an unsafe use not reported.
  body("t<int>", Lifetime, 6);
  body("t<long>", Lifetime, 6, Mechanism::UncheckedAnnotation).Reported =
      ReportedUse::Invalidated;
  EXPECT_EQ(charges(),
            (Charges{"body:lifetime@1", "body:lifetime@2", "body:lifetime@3",
                     "body:lifetime@4", "body:lifetime@5", "body:lifetime@6"}));
  EXPECT_EQ(R.Charges[0].Reported, ReportedUse::Dangling);
  EXPECT_EQ(R.Charges[1].Reported, ReportedUse::Dangling);
  EXPECT_EQ(R.Charges[2].Reported, ReportedUse::None);
  EXPECT_EQ(R.Charges[3].Reported, ReportedUse::Dangling);
  EXPECT_EQ(R.Charges[4].Reported, ReportedUse::Invalidated);
  EXPECT_EQ(R.Charges[5].Reported, ReportedUse::None);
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
  addConditionalVerdict(Guarded.Conditional, Mechanism::WebKitRefCounted);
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

TEST_F(UnsafetyScoreAnalysisTest, IntoIsOnlyRecordedWithIntoExports) {
  // What decides Into exports is left out of a charge that has none: what a
  // callee that is not known may do, and a callee exporting only a cast.
  CallArgument Own{0};
  Own.IfUnknown = UnknownArgument::Reference;
  Own.Into = Mechanism::OwnStorage;
  call("a", "ext", 10, {Own});
  exported("cast", Cast, 1, 0);
  call("a", "cast", 20, {Own});
  exported("store", Escape, 2, ImplicitObjectParam, ExportKind::Into);
  CallArgument OwnObject{ImplicitObjectParam};
  OwnObject.Into = Mechanism::OwnStorage;
  call("a", "store", 30, {OwnObject});
  EXPECT_EQ(charges(),
            (Charges{"call@10#0 [escape=1]", "call@20#0 [cast=1]",
                     "call@30#4294967295 [escape-into=1] into=own-storage"}));
}

TEST_F(UnsafetyScoreAnalysisTest, ForwardingArgumentsCreditedByLifetimeSafety) {
  // f2(p) { int x; p = &x; return g(p); }: the argument may be the
  // parameter (origins are flow-insensitive) and is credited by lifetime
  // safety. Where g is vouched for, that decides g's export at the call;
  // where it is not, the export is f2's callers', as for any forwarding
  // argument: it is not lost.
  for (bool Vouched : {false, true}) {
    LU = std::make_unique<LUSummary>(
        llvm::Triple("arm64-apple-macosx"),
        NestedBuildNamespace(
            {BuildNamespace(BuildNamespaceKind::LinkUnit, "TestLU")}));
    Entities.clear();
    NumSummaries = 0;
    exported("g", Lifetime, 1, 0);
    summary("g").Definition->LifetimeVouched = Vouched;
    CallArgument A = forwards(0, 0);
    A.Lifetime = Mechanism::LifetimeSafety;
    call("f2", "g", 10, {A});
    call("use", "f2", 20);
    EXPECT_EQ(charges(), Vouched ? Charges{"call@10#0 [lifetime=1] "
                                           "lifetime=lifetime-safety fwd=0"}
                                 : Charges{"call@20#0 [lifetime=1]"});
  }
}

TEST_F(UnsafetyScoreAnalysisTest, LifetimeSafetyDecidesForVouchedCallees) {
  // unvouched(p) { return *p; } in a translation unit without the analysis.
  exported("unvouched", Lifetime, 1, 0);
  summary("unvouched").Definition->LifetimeVouched = false;
  call("a", "unvouched", 10, {known(0, Mechanism::LifetimeSafety)});
  // Static storage and WebKit's rules decide whatever the callee.
  call("b", "unvouched", 20, {known(0, Mechanism::StaticStorage)});
  CallArgument Guarded = known(0, Mechanism::LifetimeSafety);
  addConditionalVerdict(Guarded.Conditional, Mechanism::WebKitRefCounted);
  call("c", "unvouched", 30, {Guarded});
  // A forwarder the analysis vouches for brings what it forwards to.
  call("mid", "unvouched", 40, {forwards(0, 0)});
  call("d", "mid", 50, {known(0, Mechanism::LifetimeSafety)});
  // read(p) { return *p; }, top(p) { return read(p); }, both vouched.
  exported("read", Lifetime, 2, 0);
  call("top", "read", 60, {forwards(0, 0)});
  call("e", "top", 70, {known(0, Mechanism::LifetimeSafety)});
  // A callee the link unit does not define needs nothing.
  CallArgument Passed = known(0, Mechanism::LifetimeSafety);
  Passed.IfUnknown = UnknownArgument::Pointer;
  call("f", "ext", 80, {Passed});
  // Where lifetime safety decides, the conditional mechanisms do not count.
  call("g", "read", 90, {Guarded});
  EXPECT_EQ(charges(),
            (Charges{"call@10#0 [lifetime=1]",
                     "call@20#0 [lifetime=1] lifetime=static-storage",
                     "call@30#0 [lifetime=1] ?webkit-ref-counted",
                     "call@50#0 [lifetime=1]",
                     "call@70#0 [lifetime=1] lifetime=lifetime-safety",
                     "call@80#0 [lifetime=1,bounds=1,escape=1] "
                     "lifetime=lifetime-safety",
                     "call@90#0 [lifetime=1] lifetime=lifetime-safety"}));
}

TEST_F(UnsafetyScoreAnalysisTest, OpaqueExportsAreNotDecided) {
  exported("load", Lifetime, 1, 0, ExportKind::Opaque);
  // A lambda's captures are exported for `this`.
  exported("lambda", Lifetime, 2, ImplicitObjectParam, ExportKind::Opaque);
  call("a", "load", 10, {known(0, Mechanism::LifetimeSafety)});
  call("a", "lambda", 11);
  EXPECT_EQ(charges(), (Charges{"call@10#0 [lifetime-opaque=1]",
                                "call@11#4294967295 [lifetime-opaque=1]"}));
  EXPECT_EQ(unsafe(Lifetime, AtCall), 2u);
}

TEST_F(UnsafetyScoreAnalysisTest, ImplicitObjectTakesOnlyCast) {
  constexpr unsigned This = ImplicitObjectParam;
  // helper(T *p) { p->x; return p->u.f; }
  exported("helper", Lifetime, 1, 0);
  exported("helper", Union, 2, 0);
  // T::get() { return static_cast<D *>(this)->y; }
  // T::m() { helper(this); return get(); }
  exported("get", Cast, 3, This);
  call("m", "helper", 10, {forwards(0, This)});
  call("m", "get", 11, {forwards(This, This)});
  // b() { T t; t.m(); }  c() { T t; t.m(); }
  call("b", "m", 20);
  call("c", "m", 30);
  // Which member of a union in `this` is active is not the callers' of m:
  // it is charged at the call in m. The lifetime of `this` is charged where
  // the callers of m name the object, not at the call in m. The downcast of
  // `this` is charged at each call of m.
  EXPECT_EQ(charges(),
            (Charges{"call@10#0 [union=1]", "call@20#4294967295 [cast=1]",
                     "call@30#4294967295 [cast=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, ThisPassedAsAnArgument) {
  constexpr unsigned This = ImplicitObjectParam;
  // helper(T *p) { return p->x + *p->q; } (a static member or not)
  exported("helper", Lifetime, 1, 0);
  exported("helper", Lifetime, 1, 0, ExportKind::Opaque);
  exported("helper", Escape, 2, 0);
  // View::elem() const { return *begin; } (an element through `this`)
  exported("elem", Lifetime, 3, This);
  // helper2(T *p) { return *static_cast<D *>(p); }
  exported("helper2", Cast, 4, 0);
  // Sub::set(int *q) { this->q = q; }
  exported("set", Escape, 5, This, ExportKind::Into);
  // T::m() { helper(this); helper(&this->x); elem(); helper2(this);
  //          helper2(&this->sub); sub.set(q); }
  call("m", "helper", 10, {forwards(0, This)});
  CallArgument Field = forwards(0, This);
  Field.ForwardsOpaque = true;
  call("m", "helper", 11, {Field});
  call("m", "elem", 12, {forwards(This, This)});
  call("m", "helper2", 13, {forwards(0, This)});
  call("m", "helper2", 14, {Field});
  CallArgument Sub = forwards(This, This);
  Sub.ForwardsOpaque = true;
  call("m", "set", 15, {Sub});
  call("use", "m", 20);
  // The lifetime of `this` itself, or of a part of it, is charged where the
  // callers of m name the object; what it holds, what escapes and the
  // lifetime of the elements of a view are charged at the calls. A cast of
  // `this` is the callers' of m, one of a part of it is charged at the call
  // in m; what is stored in a part of the object is stored in the object.
  EXPECT_EQ(charges(),
            (Charges{"call@10#0 [lifetime-opaque=1,escape=1]",
                     "call@11#0 [lifetime-opaque=1,escape=1]",
                     "call@12#4294967295 [lifetime=1]", "call@14#0 [cast=1]",
                     "call@20#4294967295 [cast=1,escape-into=1]"}));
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

TEST_F(UnsafetyScoreAnalysisTest, ArgumentsThatMayBeLocalChargeTheCall) {
  // load(W w) { return *w.p; }
  exported("load", Lifetime, 1, 0, ExportKind::Opaque);
  // mid(W w, bool c) { return load(c ? w : other()); }
  CallArgument Local = forwards(0, 0);
  Local.ForwardsOpaque = Local.ForwardsLocal = true;
  call("mid", "load", 4, {Local});
  // use() { load("a"_s); mid("a"_s, c); }
  CallArgument Literal{0};
  Literal.Opaque = Mechanism::StaticStorage;
  call("use", "load", 10, {Literal});
  call("use", "mid", 12, {Literal});
  // What `other()` returns is mid's, charged at its call once; what its
  // callers pass is theirs, which the literal decides.
  EXPECT_EQ(charges(), (Charges{"call@4#0 [lifetime-opaque=1]",
                                "call@10#0 [lifetime-opaque=1]",
                                "call@12#0 [lifetime-opaque=1]"}));
  EXPECT_EQ(unsafe(Lifetime, AtCall), 1u);
}

TEST_F(UnsafetyScoreAnalysisTest, ChargesRecordTheRootsOfUndecidedExports) {
  // check(p) { return static_cast<D *>(p); }, a checked downcast;
  // mid(p) { return check(p); } top(p) { return mid(p); }
  exported("check", Cast, 1, 0);
  exported("check", Lifetime, 1, 0);
  call("mid", "check", 2, {forwards(0, 0)});
  call("top", "mid", 3, {forwards(0, 0)});
  // mixed(p) { (void)static_cast<E *>(p)->u.f; return check(p); }
  exported("mixed", Cast, 4, 0);
  exported("mixed", Union, 4, 0);
  call("mixed", "check", 5, {forwards(0, 0)});
  // Through `this`: T::m() { return check(this); }, and what a callee not
  // known may do with a pointer (its bounds) has no root.
  call("m", "check", 6, {forwards(0, ImplicitObjectParam)});
  CallArgument Unknown = forwards(0, 0);
  Unknown.IfUnknown = UnknownArgument::Pointer;
  call("ext", "undefined", 7, {Unknown});
  call("use", "top", 10);
  call("use", "mixed", 11);
  call("use", "m", 12);
  call("use", "ext", 13);
  addressTaken("use", "top");
  EXPECT_EQ(charges(), (Charges{"call@10#0 [lifetime=1,cast=1]",
                                "call@11#0 [lifetime=1,cast=1,union=1]",
                                "call@12#4294967295 [cast=1]",
                                "call@13#0 [lifetime=1,bounds=1,escape=1]",
                                "body-fallback@903#0 [lifetime=1,cast=1]"}));
  constexpr unsigned BoundsRoots = 0, CastRoots = 1, UnionRoots = 2;
  using Names = std::vector<std::string>;
  EXPECT_EQ(rootsOf(0, CastRoots), Names{"check"});
  EXPECT_EQ(rootsOf(1, CastRoots), (Names{"check", "mixed"}));
  EXPECT_EQ(rootsOf(1, UnionRoots), Names{"mixed"});
  EXPECT_EQ(rootsOf(2, CastRoots), Names{"check"});
  EXPECT_EQ(R.Charges[3].Roots[BoundsRoots], std::nullopt);
  EXPECT_EQ(rootsOf(4, CastRoots), Names{"check"});
  // The slots without exports, or that a call decides, have no roots.
  EXPECT_EQ(R.Charges[0].Roots[BoundsRoots], std::nullopt);
  EXPECT_EQ(R.Charges[0].Roots[UnionRoots], std::nullopt);
  // Roots are named.
  EXPECT_NE(R.getEntity(entity("check")), nullptr);
}

TEST_F(UnsafetyScoreAnalysisTest, RootsOfCopiesFamiliesAndManyFunctions) {
  constexpr unsigned CastRoots = 1;
  using Names = std::vector<std::string>;
  // Copies of a call at one location (an inline function in two
  // translation units) whose callees differ: the union of their roots.
  exported("x.1", Cast, 1, 0);
  exported("x.2", Cast, 1, 0);
  call("c.1", "x.1", 10);
  call("c.2", "x.2", 10);
  // A virtual call: the union of the roots of the family's methods.
  virtualMethod("Base::f");
  virtualMethod("Derived::f", {"Base::f"});
  exported("Base::f", Cast, 2, 0);
  exported("Derived::f", Cast, 3, 0);
  call("v", "Base::f", 20, {}, CallKind::Virtual);
  // A slot with MaxRoots roots has them; one with more has none.
  for (unsigned I = 0; I <= MaxRoots; ++I) {
    std::string Helper = "h" + std::to_string(I);
    exported(Helper, Cast, 30 + I, 0);
    if (I < MaxRoots)
      call("most", Helper, 60 + I, {forwards(0, 0)});
    call("over", Helper, 80 + I, {forwards(0, 0)});
  }
  call("use", "most", 102);
  call("use", "over", 103);
  std::vector<std::string> All = charges();
  auto Index = [&](llvm::StringRef Prefix) -> unsigned {
    for (auto [I, D] : llvm::enumerate(All))
      if (llvm::StringRef(D).starts_with(Prefix))
        return I;
    ADD_FAILURE() << "no charge " << Prefix.str();
    return 0;
  };
  EXPECT_EQ(rootsOf(Index("call@10#0"), CastRoots), (Names{"x.1", "x.2"}));
  EXPECT_EQ(rootsOf(Index("call@20#0"), CastRoots),
            (Names{"Base::f", "Derived::f"}));
  EXPECT_EQ(rootsOf(Index("call@102#0"), CastRoots).size(), MaxRoots);
  EXPECT_EQ(R.Charges[Index("call@103#0")].Roots[CastRoots], std::nullopt);
  // The sets of more are not kept.
  for (const std::vector<EntityId> &Set : R.Owners)
    EXPECT_LE(Set.size(), MaxRoots);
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
  addConditionalVerdict(Guarded.Conditional, Mechanism::WebKitRefCounted);
  call("mid", "deref", 4, {Guarded});
  call("use", "mid", 3);
  EXPECT_EQ(charges(),
            (Charges{"call@2#0 [lifetime=1,cast=1] lifetime=lifetime-safety "
                     "fwd=0",
                     "call@3#0 [lifetime=1,cast=1]"}));
  EXPECT_EQ(unsafe(Cast, AtCall), 1u);
  EXPECT_EQ(unsafe(Lifetime, AtCall), 1u);
}

TEST_F(UnsafetyScoreAnalysisTest, ForwardingBetweenParameters) {
  exported("deref", Cast, 1, 0);
  // swap(a, b) { return deref(b); }
  call("swap", "deref", 2, {forwards(0, 1)});
  call("use", "swap", 3);
  EXPECT_EQ(charges(), (Charges{"call@3#1 [cast=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, ExportsAreOnePerSlot) {
  exported("deref", Cast, 1, 0);
  exported("deref", Cast, 2, 0);
  // twice(p) { return deref(p) + deref(p); }
  call("twice", "deref", 3, {forwards(0, 0)});
  call("twice", "deref", 3, {forwards(0, 0)}).Ordinal = 1;
  // four(p) { return twice(p) + twice(p); }
  call("four", "twice", 4, {forwards(0, 0)});
  call("four", "twice", 5, {forwards(0, 0)});
  // locals() { int a, b; twice(&a); twice(&b); } pays each call.
  call("locals", "twice", 6);
  call("locals", "twice", 7);
  call("use", "four", 8);
  // A function exports at most one obligation in each slot for a
  // parameter, its calls' included: the counts do not multiply along the
  // chains of calls.
  EXPECT_EQ(charges(), (Charges{"call@6#0 [cast=1]", "call@7#0 [cast=1]",
                                "call@8#0 [cast=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, ArgumentAndOpaqueSlotsAreKeptApart) {
  // f(S *s) { return deref(s->p); }: f dereferences s (an Argument export)
  // and passes s->p, computed from s, to deref (an Opaque one).
  exported("deref", Lifetime, 1, 0);
  exported("f", Lifetime, 2, 0);
  CallArgument Field = forwards(0, 0);
  Field.ForwardsOpaque = true;
  call("f", "deref", 2, {Field});
  // g(p) { return *ident(p); } with ident not known: what ident may do with
  // p (an Argument export) and the dereference of its result (Opaque).
  exported("g", Lifetime, 4, 0, ExportKind::Opaque);
  CallArgument Unknown = forwards(0, 0);
  Unknown.IfUnknown = UnknownArgument::Pointer;
  call("g", "ident", 4, {Unknown});
  // u() { f(&gs); g(&gx); }: static storage decides the Argument exports,
  // not the Opaque ones, which the calls pay (one each).
  call("u", "f", 10, {known(0, Mechanism::StaticStorage)});
  call("u", "g", 11, {known(0, Mechanism::StaticStorage)});
  EXPECT_EQ(charges(),
            (Charges{"call@10#0 [lifetime-opaque=1]",
                     "call@11#0 [lifetime-opaque=1,bounds=1,escape=1]"}));
  EXPECT_EQ(unsafe(Lifetime, AtCall), 2u);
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
  // only brings the Cast export; a's own Cast export is one with it.
  exported("a", Cast, 8, 0);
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
                     "call@6#0 [lifetime=1,cast=1]",
                     "call@7#0 [lifetime=1,cast=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, RecursionLeavingByTwoChains) {
  exported("deref", Cast, 1, 0);
  // r(p) { deref(p); deref(p); r(p); }
  call("r", "deref", 2, {forwards(0, 0)});
  call("r", "deref", 3, {forwards(0, 0)});
  call("r", "r", 4, {forwards(0, 0)});
  call("use", "r", 5);
  EXPECT_EQ(charges(), (Charges{"call@5#0 [cast=1]"}));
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
  exported("mid", Cast, 5, 0, ExportKind::Opaque);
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

TEST_F(UnsafetyScoreAnalysisTest, AFallbackPaysOneObligationPerCategory) {
  // The copy for the unknown callers pays as a call deciding nothing: one
  // of the Argument and Opaque obligations of a category.
  exported("deref", Lifetime, 1, 0);
  exported("deref", Lifetime, 2, 0, ExportKind::Opaque);
  addressTaken("a", "deref");
  define("deref", 50, FunctionVisibility::Internal);
  EXPECT_EQ(charges(), (Charges{"body-fallback@50#0 [lifetime=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, ArgumentsOfSeveralParameters) {
  // jump(t) { *(D *)t; store(t); } exports a Cast, a Lifetime and an Escape.
  exported("jump", Cast, 1, 0);
  exported("jump", Lifetime, 1, 0);
  exported("jump", Escape, 2, 0);
  // branch(c, p, q) { jump(c ? p : q); }
  CallArgument Either = forwards(0, 1);
  Either.ForwardsOpaque = true;
  Either.ForwardsAlso = {2};
  call("branch", "jump", 3, {Either});
  call("use", "branch", 10);
  // Both parameters take the Lifetime and Escape exports (as Opaque ones);
  // the Cast stays with the first only.
  EXPECT_EQ(charges(),
            (Charges{"call@10#1 [lifetime-opaque=1,cast=1,escape-opaque=1]",
                     "call@10#2 [lifetime-opaque=1,escape-opaque=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, ClosuresGivenToAnObjectChargeTheCall) {
  // Map::ensure(const K &k, F f) { m_keys.add(k); f(); }
  exported("ensure", Escape, 1, ImplicitObjectParam, ExportKind::Into);
  // get(const K &key, int &n) { map().ensure(key, [&] { compute(n); }); },
  // the map not its own; own(...) { Map m; m.ensure(key, [&] {...}); }
  CallArgument Closure = forwards(1, 1);
  Closure.ForwardsOpaque = true;
  call("get", "ensure", 2, {forwards(0, 0), Closure});
  CallArgument Own{ImplicitObjectParam};
  Own.Into = Mechanism::OwnStorage;
  call("own", "ensure", 3, {forwards(0, 0), Closure, Own});
  call("use", "get", 10);
  call("use", "own", 11);
  // What ensure stores in the map is charged at its call, not taken by the
  // parameters the closure captures; storage of the caller's own decides
  // it at the call.
  EXPECT_EQ(charges(),
            (Charges{"call@2#4294967295 [escape-into=1]",
                     "call@3#4294967295 [escape-into=1] into=own-storage"}));
}

TEST_F(UnsafetyScoreAnalysisTest, BoundariesAreChargedAtTheirDefinition) {
  // release(p) { *(T *)p; }, a boundary, internal.
  exported("release", Cast, 1, 0);
  exported("release", Lifetime, 1, 0);
  define("release", 50, FunctionVisibility::Internal);
  summary("release").Definition->Annotations.push_back(
      {AnnotationKind::Boundary, ImplicitObjectParam});
  // free(p) { release(p); } (a boundary too), destroy(p) { free(p); },
  // use() { destroy(x); destroy(y); }
  call("free", "release", 2, {forwards(0, 0)});
  define("free", 51, FunctionVisibility::Internal);
  summary("free").Definition->Annotations.push_back(
      {AnnotationKind::Boundary, ImplicitObjectParam});
  call("destroy", "free", 3, {forwards(0, 0)});
  call("use", "destroy", 10);
  call("use", "destroy", 11);
  // What a boundary exports is charged once, at its definition, as if its
  // callers were not known; its calls charge nothing and forward nothing.
  EXPECT_EQ(charges(), (Charges{"body-fallback@50#0 [lifetime=1,cast=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, VirtualCallsSkipBoundaryOverrides) {
  // Heap::release(p) { (T *)p; }, a boundary; Pool::release(p) { *p; }
  // overrides it. Only::release(p) { (T *)p; } is a boundary alone.
  virtualMethod("Heap::release");
  virtualMethod("Pool::release", {"Heap::release"});
  virtualMethod("Only::release");
  exported("Heap::release", Cast, 1, 0);
  define("Heap::release", 50, FunctionVisibility::Internal);
  summary("Heap::release")
      .Definition->Annotations.push_back(
          {AnnotationKind::Boundary, ImplicitObjectParam});
  exported("Pool::release", Lifetime, 2, 0);
  exported("Only::release", Cast, 3, 0);
  define("Only::release", 51, FunctionVisibility::Internal);
  summary("Only::release")
      .Definition->Annotations.push_back(
          {AnnotationKind::Boundary, ImplicitObjectParam});
  call("use", "Heap::release", 10, {}, CallKind::Virtual);
  call("use", "Only::release", 11, {}, CallKind::Virtual);
  // A virtual call is charged what the overrides that are not boundaries
  // export, as a direct call of a boundary is charged nothing; the
  // boundaries are charged at their definitions.
  EXPECT_EQ(charges(),
            (Charges{"call@10#0 [lifetime=1]", "body-fallback@50#0 [cast=1]",
                     "body-fallback@51#0 [cast=1]"}));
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

TEST_F(UnsafetyScoreAnalysisTest, VirtualCallsChargeTheMaximumOfEachSlot) {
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
            (Charges{"call@10#0 [lifetime=1,cast=1]", "call@11#0 [cast=1]"}));
  EXPECT_EQ(calleeOf("call@10#0 [lifetime=1,cast=1]"), entity("Base::f"));
}

TEST_F(UnsafetyScoreAnalysisTest, VirtualCallsChargeTheMaximumForwardedOrNot) {
  // B::get(p) { d(p); }, D::get(p) { b(p); }: as if inlined, a call of the
  // family reaches what each method forwards to, forwarded or not.
  virtualMethod("B::get");
  virtualMethod("D::get", {"B::get"});
  exported("d", Cast, 1, 0);
  exported("b", Bounds, 1, 0);
  call("B::get", "d", 2, {forwards(0, 0)});
  call("D::get", "b", 3, {forwards(0, 0)});
  call("use", "B::get", 10, {}, CallKind::Virtual);
  call("mid", "B::get", 11, {forwards(0, 0)}, CallKind::Virtual);
  call("use", "mid", 12);
  EXPECT_EQ(charges(), (Charges{"call@10#0 [bounds=1,cast=1]",
                                "call@12#0 [bounds=1,cast=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, DecoyCannotHideACast) {
  // B::f(p) { (T *)p; }, Decoy::f(p) { *p; *p; *p; }: a call whose argument
  // decides the dereferences is still charged B::f's cast.
  virtualMethod("B::f");
  virtualMethod("Decoy::f", {"B::f"});
  for (unsigned Line : {1, 2, 3})
    exported("Decoy::f", Lifetime, Line, 0);
  exported("B::f", Cast, 4, 0);
  call("a", "B::f", 10, {known(0, Mechanism::LifetimeSafety)},
       CallKind::Virtual);
  call("b", "B::f", 20, {}, CallKind::Virtual);
  EXPECT_EQ(charges(),
            (Charges{"call@10#0 [lifetime=1,cast=1] lifetime=lifetime-safety",
                     "call@20#0 [lifetime=1,cast=1]"}));
  EXPECT_EQ(unsafe(Cast, AtCall), 2u);
  EXPECT_EQ(unsafe(Lifetime, AtCall), 1u);
}

TEST_F(UnsafetyScoreAnalysisTest, SpecializationsOfOneDefinition) {
  // Two specializations of a template: the same definition, the same code.
  virtualMethod("B::f");
  for (llvm::StringRef M : {"T<long>::f", "T<int>::f"}) {
    virtualMethod(M, {"B::f"});
    define(M, 20, FunctionVisibility::Discardable);
    exported(M, Cast, 1, 0);
  }
  call("use", "B::f", 30, {}, CallKind::Virtual);
  EXPECT_EQ(charges(), (Charges{"call@30#0 [cast=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, MethodsCountTheirVirtualCalls) {
  // X::f(p) { g->h(p); } calls a family one of whose methods casts p and
  // the other indexes it; Y::f(p) reads a union through it. A call of B::f
  // is charged each of them.
  virtualMethod("B::f");
  virtualMethod("X::f", {"B::f"});
  virtualMethod("Y::f", {"B::f"});
  virtualMethod("G::h");
  virtualMethod("G1::h", {"G::h"});
  virtualMethod("G2::h", {"G::h"});
  exported("G1::h", Cast, 1, 0);
  for (unsigned Line : {5, 6, 7})
    exported("G2::h", Bounds, Line, 0);
  call("X::f", "G::h", 2, {forwards(0, 0)}, CallKind::Virtual);
  exported("Y::f", Union, 3, 0);
  exported("Y::f", Union, 4, 0);
  call("use", "B::f", 10, {}, CallKind::Virtual);
  EXPECT_EQ(charges(), (Charges{"call@10#0 [bounds=1,cast=1,union=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, DecoratorsCostWhatTheirFamilyCosts) {
  // D::f(p) { inner->f(p); } forwards to its own family, C::f(p) indexes p
  // three times: a call of the family, the decorator's included, costs
  // C::f's.
  virtualMethod("B::f");
  virtualMethod("C::f", {"B::f"});
  virtualMethod("D::f", {"B::f"});
  for (unsigned Line : {1, 2, 3})
    exported("C::f", Bounds, Line, 0);
  call("D::f", "B::f", 4, {forwards(0, 0)}, CallKind::Virtual);
  call("use", "B::f", 10, {}, CallKind::Virtual);
  EXPECT_EQ(charges(), (Charges{"call@10#0 [bounds=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, DelegatingOverrideIsNotZero) {
  // Deleg::f(p) { inner->f(p); }, defined first, only delegates; Impl::f(p)
  // { g->h(p); } only costs through its own virtual call. The family costs
  // what Impl::f brings, not nothing.
  virtualMethod("B::f");
  virtualMethod("Deleg::f", {"B::f"});
  virtualMethod("Impl::f", {"B::f"});
  define("Deleg::f", 1, FunctionVisibility::Discardable);
  define("Impl::f", 2, FunctionVisibility::Discardable);
  virtualMethod("H::h");
  exported("H::h", Cast, 3, 0);
  call("Deleg::f", "B::f", 4, {forwards(0, 0)}, CallKind::Virtual);
  call("Impl::f", "H::h", 5, {forwards(0, 0)}, CallKind::Virtual);
  call("use", "B::f", 10, {}, CallKind::Virtual);
  EXPECT_EQ(charges(), (Charges{"call@10#0 [cast=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, RecursionThroughAFamilyIsOneInlinedBody) {
  // Composite::draw(p) { (T *)p; for (c : children) c->draw(p); } may reach
  // either leaf, or itself: as a direct recursion, the cycle is one inlined
  // body, charged the composite's cast and the worst leaf's, one in each
  // slot.
  virtualMethod("Shape::draw");
  virtualMethod("Composite::draw", {"Shape::draw"});
  virtualMethod("Leaf1::draw", {"Shape::draw"});
  virtualMethod("Leaf2::draw", {"Shape::draw"});
  exported("Composite::draw", Cast, 1, 0);
  exported("Leaf1::draw", Cast, 2, 0);
  exported("Leaf2::draw", Cast, 3, 0);
  exported("Leaf2::draw", Cast, 4, 0);
  exported("Leaf1::draw", Bounds, 6, 0);
  call("Composite::draw", "Shape::draw", 5, {forwards(0, 0)},
       CallKind::Virtual);
  call("use", "Shape::draw", 10, {}, CallKind::Virtual);
  EXPECT_EQ(charges(), (Charges{"call@10#0 [bounds=1,cast=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, MutualRecursionThroughFamiliesIsLinear) {
  // Comp::m_i(p) { a->m_{i+1}(p) + b->m_i(p) + *p; } for N families, each
  // of one method: the cycle is one inlined body, charged one dereference,
  // however many calls go round it.
  for (unsigned N : {8u, 16u}) {
    LU = std::make_unique<LUSummary>(
        llvm::Triple("arm64-apple-macosx"),
        NestedBuildNamespace(
            {BuildNamespace(BuildNamespaceKind::LinkUnit, "TestLU")}));
    Entities.clear();
    NumSummaries = 0;
    auto Name = [](llvm::StringRef Class, unsigned I) {
      return (Class + "::m" + llvm::Twine(I)).str();
    };
    for (unsigned I = 0; I < N; ++I) {
      virtualMethod(Name("Node", I), {}, /*Defined=*/false);
      virtualMethod(Name("Comp", I), {Name("Node", I)});
      exported(Name("Comp", I), Lifetime, I + 1, 0);
      call(Name("Comp", I), Name("Node", (I + 1) % N), 100 + I,
           {forwards(0, 0)}, CallKind::Virtual);
      call(Name("Comp", I), Name("Node", I), 200 + I, {forwards(0, 0)},
           CallKind::Virtual);
    }
    call("use", Name("Node", 0), 300, {}, CallKind::Virtual);
    EXPECT_EQ(charges(), (Charges{"call@300#0 [lifetime=1]"}));
  }
}

TEST_F(UnsafetyScoreAnalysisTest, EachSlotOfTheWorstMethods) {
  // E::f(p) stores p twice, N::f(p) indexes it; fwd(p) { b->f(p); }. A
  // caller passing static storage decides E::f's escapes, not N::f's index.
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
  EXPECT_EQ(charges(),
            (Charges{"call@20#0 [bounds=1,escape=1] escape=static-storage"}));
  EXPECT_EQ(unsafe(Escape, AtCall), 0u);
  EXPECT_EQ(unsafe(Bounds, AtCall), 1u);
}

TEST_F(UnsafetyScoreAnalysisTest, VirtualCallsTakeTheMaximumOfOpaqueExports) {
  virtualMethod("B::f");
  virtualMethod("D::f", {"B::f"});
  exported("B::f", Lifetime, 1, 0, ExportKind::Opaque);
  exported("D::f", Lifetime, 2, 0, ExportKind::Opaque);
  exported("D::f", Lifetime, 3, 0, ExportKind::Opaque);
  call("use", "B::f", 10, {}, CallKind::Virtual);
  // A method exporting an Argument obligation of the category: the family
  // exports it and the Opaque one, which a call deciding nothing pays one
  // obligation of.
  virtualMethod("G::f");
  virtualMethod("H::f", {"G::f"});
  exported("G::f", Lifetime, 4, 0, ExportKind::Opaque);
  exported("H::f", Lifetime, 5, 0);
  call("use", "G::f", 20, {}, CallKind::Virtual);
  EXPECT_EQ(charges(), (Charges{"call@10#0 [lifetime-opaque=1]",
                                "call@20#0 [lifetime=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, ConditionalMechanismsDecideTheMaximum) {
  // A guardian of what the call passes may decide B::f's dereferences where
  // the WebKit rules are in force (the report says); D::f's index stays.
  virtualMethod("B::f");
  virtualMethod("D::f", {"B::f"});
  exported("B::f", Lifetime, 1, 0);
  exported("B::f", Lifetime, 2, 0);
  exported("D::f", Bounds, 3, 0);
  CallArgument Guarded{0};
  addConditionalVerdict(Guarded.Conditional, Mechanism::WebKitRefCounted);
  call("use", "B::f", 10, {Guarded}, CallKind::Virtual);
  EXPECT_EQ(charges(),
            (Charges{"call@10#0 [lifetime=1,bounds=1] ?webkit-ref-counted"}));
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
  // call, unless the definition of the callee charges its returns for it
  // (`lib` declares it where it is defined; `bare` does not).
  summary("lib").Definition->NonNullReturn = true;
  auto TrustsResult = [&](unsigned Line, llvm::StringRef Callee) {
    call("a", Callee, Line);
    body("a", Null, Line, Mechanism::UncheckedAnnotation).Trusts =
        entity(Callee);
  };
  TrustsResult(50, "ext");
  TrustsResult(55, "lib");
  exported("bare", Escape, 2, 0);
  TrustsResult(60, "bare");
  summary("a").TrustedDeclarations.push_back(
      {entity("bare"), "bare", false, {0, 160, 6, 0}});
  // Located by a summary after the one trusting it.
  body("a", Null, 70, Mechanism::UncheckedAnnotation).Trusts = entity("later");
  summary("z").TrustedDeclarations.push_back(
      {entity("later"), "later", false, {0, 170, 6, 0}});
  EXPECT_EQ(charges(),
            (Charges{"body:escape@30", "body:null@50=unchecked-annotation",
                     "body:null@60=unchecked-annotation",
                     "body:null@70=unchecked-annotation",
                     "call@5#0 [escape=1] escape=unchecked-annotation",
                     "call@10#0 [escape=1] escape=unchecked-annotation",
                     "call@20#0 [escape=1]", "call@40#0 [escape=1]",
                     "call@55#0 [escape=1]", "call@60#0 [escape=1]"}));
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
  // helper(p, q) forwards to set(p, q): its callers are charged the escapes,
  // as if set were inlined, and one passing a string literal is not. An
  // opaque escape (a pointer below the outer level of q) is not decided by
  // it.
  exported("set", Escape, 1, 0);
  exported("set", Escape, 2, 1, ExportKind::Opaque);
  call("helper", "set", 10, {forwards(0, 0), forwards(1, 1)});
  CallArgument Static{0}, StaticToo{1};
  Static.Escape = StaticToo.Escape = Mechanism::StaticStorage;
  call("a", "helper", 20, {Static, StaticToo});
  call("b", "helper", 30);
  EXPECT_EQ(charges(),
            (Charges{"call@20#0 [escape=1] escape=static-storage",
                     "call@20#1 [escape-opaque=1]", "call@30#0 [escape=1]",
                     "call@30#1 [escape-opaque=1]"}));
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
  exported("checked", Escape, 2, 0, ExportKind::Opaque);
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
  EXPECT_EQ(charges(), (Charges{"body:escape@1", "call@15#0 [escape=1]",
                                "call@17#0 [lifetime=1,escape-opaque=1]",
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
  // its parameter: the call of f0 is charged one dereference, from one row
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
  EXPECT_EQ(C[0], "call@5#0 [lifetime=1]");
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
  // A fallback is owned by the function.
  EXPECT_EQ(OwnersOf(4), std::vector<EntityId>{entity("deref")});
  EXPECT_FALSE(R.Charges[4].Callee);
  // The sets are shared, sorted and unique.
  EXPECT_EQ(R.Owners.size(), 4u);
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
  EXPECT_EQ(charges(), (Charges{"call@5#0 [lifetime=1,cast=1]",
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

TEST_F(UnsafetyScoreAnalysisTest, ExportsOfSeveralParametersFollowTheLowest) {
  // h(a, b, c) { return *(c ? a : b); } depends on a and b: it is exported
  // for a. w1(p) { return h(p, 0, 1); } forwards a, so its callers are
  // charged; w2(p) { int z; return h(&z, p, 1); } does not, so it is charged
  // at its call.
  exported("h", Lifetime, 1, 0, ExportKind::Opaque);
  call("w1", "h", 2, {forwards(0, 0)});
  call("w2", "h", 3, {forwards(1, 0)});
  call("u", "w1", 10);
  call("u", "w2", 11);
  EXPECT_EQ(charges(), (Charges{"call@3#0 [lifetime-opaque=1]",
                                "call@10#0 [lifetime-opaque=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, CopiesOfACallForwardingDifferently) {
  // Copies of a call, one forwarding the parameter of its caller (and
  // deciding the lifetime of what it passes), one not, whose callees export
  // different obligations: everything is charged, each slot of either.
  for (int I = 0; I < 5; ++I)
    exported("x.1", Cast, 1 + I, 0);
  exported("x.2", Bounds, 1, 0);
  CallArgument Forwarding = forwards(0, 0);
  Forwarding.Lifetime = Mechanism::LifetimeSafety;
  call("c.1", "x.1", 10, {Forwarding});
  call("c.2", "x.2", 10);
  EXPECT_EQ(charges(), (Charges{"call@10#0 [bounds=1,cast=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, FallbacksOfFunctionsAtOneLocation) {
  // Three specializations of a template, defined at the same location, whose
  // addresses are taken and that export different obligations: the unknown
  // callers are charged once for the template, the per-slot maximum of what
  // each brings, as exports are charged per call, not per specialization.
  exported("read<int>", Cast, 1, 0);
  exported("read<double>", Bounds, 1, 0);
  exported("read<char>", Cast, 1, 0);
  exported("read<char>", Lifetime, 1, 1);
  for (llvm::StringRef Fn : {"read<int>", "read<double>", "read<char>"}) {
    define(Fn, 50, FunctionVisibility::Discardable);
    addressTaken("use", Fn);
  }
  // The template's calls are charged per call, as before.
  exported("deref", Cast, 2, 0);
  call("read<int>", "deref", 3);
  call("read<double>", "deref", 4);
  EXPECT_EQ(charges(), (Charges{"call@3#0 [cast=1]", "call@4#0 [cast=1]",
                                "body-fallback@50#0 [bounds=1,cast=1]",
                                "body-fallback@50#1 [lifetime=1]"}));
  std::vector<EntityId> All = {entity("read<int>"), entity("read<double>"),
                               entity("read<char>")};
  llvm::sort(All);
  EXPECT_FALSE(R.Charges[2].Callee);
  ASSERT_TRUE(R.Charges[2].Owners);
  EXPECT_EQ(R.Owners[*R.Charges[2].Owners], All);
  ASSERT_TRUE(R.Charges[3].Owners);
  EXPECT_EQ(R.Owners[*R.Charges[3].Owners],
            std::vector<EntityId>{entity("read<char>")});
}

TEST_F(UnsafetyScoreAnalysisTest, CopiesOfAFunctionLocalToItsTranslationUnit) {
  // A lambda in an inline function of a header, passed on rather than
  // called: one entity per translation unit, the same code. Its fallback is
  // charged once, owned by both.
  for (llvm::StringRef TU : {"1", "2"}) {
    std::string Lambda = ("lambda." + TU).str();
    exported(Lambda, Cast, 1, 0);
    define(Lambda, 50, FunctionVisibility::Discardable);
    addressTaken(("use." + TU).str(), Lambda);
  }
  // Static functions of the same name in two files are two functions.
  for (llvm::StringRef Path : {"a.cpp", "b.cpp"}) {
    std::string Fn = ("helper." + Path).str();
    exported(Fn, Bounds, 1, 0);
    define(Fn, 60, FunctionVisibility::Internal);
    summary(Fn).Files[0] = file(Path);
    addressTaken(("use." + Path).str(), Fn);
  }
  EXPECT_EQ(charges(), (Charges{"body-fallback@60#0 [bounds=1]",
                                "body-fallback@60#0 [bounds=1]",
                                "body-fallback@50#0 [cast=1]"}));
  std::vector<EntityId> Both = {entity("lambda.1"), entity("lambda.2")};
  llvm::sort(Both);
  ASSERT_TRUE(R.Charges[2].Owners);
  EXPECT_EQ(R.Owners[*R.Charges[2].Owners], Both);
  EXPECT_NE(R.Charges[0].At.File, R.Charges[1].At.File);
}

TEST_F(UnsafetyScoreAnalysisTest, FallbackWithoutDefinition) {
  // A function without a definition (a global variable) is charged, and
  // located, in the first by path of the files its summary refers to.
  // Without a location, its fallback is keyed by the function.
  for (llvm::StringRef Fn : {"f", "g"}) {
    exported(Fn, Cast, 1, 0);
    summary(Fn).Definition.reset();
    summary(Fn).Files.push_back(file("a.cpp"));
  }
  charges();
  ASSERT_EQ(R.Charges.size(), 2u);
  EXPECT_EQ(R.Charges[0].Origin, ChargeOrigin::ApiFallback);
  EXPECT_EQ(R.Files[R.Charges[0].At.File], "a.cpp");
  EXPECT_NE(R.Charges[0].Callee, R.Charges[1].Callee);
  ASSERT_TRUE(R.getEntity(entity("f")));
  EXPECT_EQ(R.getEntity(entity("f"))->File, R.Charges[0].At.File);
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

TEST_F(UnsafetyScoreAnalysisTest, ForwardedExportsAreOnePerSlot) {
  // deref(p) { *p; *p; }  twice(p) { (T *)p; deref(p) + deref(p); }
  exported("deref", Lifetime, 1, 0);
  exported("deref", Lifetime, 2, 0);
  call("twice", "deref", 3, {forwards(0, 0)});
  call("twice", "deref", 3, {forwards(0, 0)}).Ordinal = 1;
  exported("twice", Cast, 4, 0);
  call("use", "twice", 10);
  EXPECT_EQ(charges(), (Charges{"call@10#0 [lifetime=1,cast=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, EachSlotOfACategoryIsKept) {
  // S::f(p) { *p; *load(p); global = load(p); keep(p); global = load(this);
  // this->q = ...; } where keep(q) stores q and load's result is opaque: for
  // p, the Argument Lifetime obligation, which the callers may decide, and
  // the Opaque one, which they may not, and keep's Argument escape and the
  // Opaque one; for `this`, the escape into the object and the opaque one.
  // Each slot is kept; a call pays one of the Argument and Opaque slots of
  // a category for an argument: the Opaque one, for `use`, which decides
  // the Argument Lifetime obligation alone. Escapes into the object are
  // another obligation.
  exported("f", Lifetime, 1, 0, ExportKind::Opaque);
  exported("f", Lifetime, 2, 0);
  exported("f", Escape, 3, 0, ExportKind::Opaque);
  exported("f", Escape, 4, ImplicitObjectParam, ExportKind::Opaque);
  exported("f", Escape, 5, ImplicitObjectParam, ExportKind::Into);
  exported("g", Escape, 6, 0);
  call("f", "g", 7, {forwards(0, 0)});
  call("use", "f", 10, {known(0, Mechanism::LifetimeSafety)});
  EXPECT_EQ(charges(),
            (Charges{"call@10#0 [lifetime-opaque=1,escape=1]",
                     "call@10#4294967295 [escape-opaque=1,escape-into=1]"}));
  EXPECT_EQ(unsafe(Lifetime, AtCall), 1u);
  EXPECT_EQ(unsafe(Escape, AtCall), 3u);
}

TEST_F(UnsafetyScoreAnalysisTest, ACallPaysOneObligationPerCategory) {
  // anchor(T *p) { g = p; h = *p; } (as Output::anchor stores a pointer and
  // what it holds): an Argument escape and an Opaque one of p. A call pays
  // one escape for its argument unless it decides both: deciding one leaves
  // the other.
  exported("anchor", Escape, 1, 0);
  exported("anchor", Escape, 2, 0, ExportKind::Opaque);
  call("none", "anchor", 10);
  CallArgument Outer{0};
  Outer.Escape = Mechanism::StaticStorage;
  call("outer", "anchor", 20, {Outer});
  CallArgument Inner{0};
  Inner.Opaque = Mechanism::StaticStorage;
  call("inner", "anchor", 30, {Inner});
  CallArgument Both = Outer;
  Both.Opaque = Mechanism::StaticStorage;
  call("both", "anchor", 40, {Both});
  // Likewise for a Lifetime obligation a conditional mechanism may decide:
  // the Opaque one nothing decides is paid, whatever is in force.
  exported("deref", Lifetime, 3, 0);
  exported("deref", Lifetime, 4, 0, ExportKind::Opaque);
  CallArgument Guarded{0};
  addConditionalVerdict(Guarded.Conditional, Mechanism::WebKitRefCounted);
  call("guarded", "deref", 50, {Guarded});
  Guarded.Opaque = Mechanism::StaticStorage;
  call("guardedLiteral", "deref", 60, {Guarded});
  EXPECT_EQ(charges(),
            (Charges{"call@10#0 [escape=1]", "call@20#0 [escape-opaque=1]",
                     "call@30#0 [escape=1]",
                     "call@40#0 [escape=1,escape-opaque=1] "
                     "escape=static-storage",
                     "call@50#0 [lifetime-opaque=1]",
                     "call@60#0 [lifetime=1,lifetime-opaque=1] "
                     "?webkit-ref-counted"}));
  EXPECT_EQ(unsafe(Escape, AtCall), 3u);
  EXPECT_EQ(unsafe(Lifetime, AtCall), 2u);
}

TEST_F(UnsafetyScoreAnalysisTest, ExportCountsOfSummaryFiles) {
  // What a summary file counts (ExportedFor) is charged as located exports
  // are, and adds to them, one in each slot.
  exported("deref", Lifetime, 1, 0);
  summary("deref").ExportedFor[0][ExportCounts::LifetimeArgument] = 2;
  summary("deref").ExportedFor[0][ExportCounts::Cast] = 1;
  call("use", "deref", 10);
  EXPECT_EQ(charges(), (Charges{"call@10#0 [lifetime=1,cast=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, CopiesTakeTheLargerCountOfEachSlot) {
  // template <class T> void t() { T::f(unknown()); }, instantiated for A,
  // whose f dereferences its parameter and casts it, and for B, whose f
  // dereferences it and indexes it: the merged call is charged each.
  exported("A::f", Lifetime, 1, 0);
  exported("A::f", Cast, 2, 0);
  exported("B::f", Lifetime, 4, 0);
  exported("B::f", Bounds, 6, 0);
  call("t<A>", "A::f", 10);
  call("t<B>", "B::f", 10);
  EXPECT_EQ(charges(), (Charges{"call@10#0 [lifetime=1,bounds=1,cast=1]"}));
}

TEST_F(UnsafetyScoreAnalysisTest, CopiesWithoutAnExportDecideNothingOfIt) {
  // As above, but A's f only casts, and B's copy decides the lifetime of
  // what it passes: A's copy, without a Lifetime export, says nothing of
  // it, so the merged call is charged B's, as B's copy decides it.
  exported("A::f", Cast, 2, 0);
  exported("B::f", Lifetime, 4, 0);
  exported("B::f", Cast, 6, 0);
  call("t<A>", "A::f", 10);
  call("t<B>", "B::f", 10, {known(0, Mechanism::LifetimeSafety)});
  EXPECT_EQ(charges(), (Charges{"call@10#0 [lifetime=1,cast=1] "
                                "lifetime=lifetime-safety"}));
}

} // namespace
