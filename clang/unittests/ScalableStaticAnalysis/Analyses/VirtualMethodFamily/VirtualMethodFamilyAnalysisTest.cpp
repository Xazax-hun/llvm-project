//===- VirtualMethodFamilyAnalysisTest.cpp -------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "VirtualMethodFamilyTestSupport.h"
#include "clang/ScalableStaticAnalysis/Analyses/VirtualMethodFamily/VirtualMethodFamily.h"
#include "clang/ScalableStaticAnalysis/Core/EntityLinker/LUSummary.h"
#include "clang/ScalableStaticAnalysis/Core/Model/BuildNamespace.h"
#include "clang/ScalableStaticAnalysis/Core/Model/EntityId.h"
#include "clang/ScalableStaticAnalysis/Core/Model/EntityName.h"
#include "clang/ScalableStaticAnalysis/Core/WholeProgramAnalysis/AnalysisDriver.h"
#include "clang/ScalableStaticAnalysis/Core/WholeProgramAnalysis/WPASuite.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Triple.h"
#include "llvm/Testing/Support/Error.h"
#include "gtest/gtest.h"

#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <utility>

using namespace clang;
using namespace ssaf;

namespace clang::ssaf {
// NOLINTNEXTLINE(misc-use-internal-linkage)
void PrintTo(const VirtualMethodFamilyAnalysisResult &R, std::ostream *OS) {
  std::string Str;
  llvm::raw_string_ostream(Str) << R;
  *OS << Str;
}
} // namespace clang::ssaf

namespace {

class VirtualMethodFamilyAnalysisTest : public VirtualMethodFamilyTestBase {
protected:
  // Parses \p Code, runs the VirtualMethod extractor over it, and drives the
  // family analysis on the extracted summaries. Must be called exactly once
  // per test, before any of the lookup helpers below.
  // \p Drop names a method whose summary is removed before the analysis.
  void analyze(llvm::StringRef Code, llvm::StringRef Drop = {}) {
    ASSERT_TRUE(runVirtualMethodExtractor(Code))
        << "failed to build the AST or instantiate the extractor";

    // Hand the extracted summaries to the analysis. The EntityIdTable is
    // copied rather than moved: the LUSummary is consumed by the driver, but
    // the ids in the result still have to be resolvable by name afterwards.
    constexpr auto LinkUnitKind = BuildNamespaceKind::LinkUnit;
    NestedBuildNamespace NS{BuildNamespace(LinkUnitKind, "TestLU")};
    llvm::Triple Target{"arm64-apple-macosx"};
    auto LU = std::make_unique<LUSummary>(Target, std::move(NS));
    getIdTable(*LU) = getIdTable(tuSummary());
    getLinkageTable(*LU) = getLinkageTable(tuSummary());
    getData(*LU) = std::move(getData(tuSummary()));
    if (!Drop.empty())
      getData(*LU)[VirtualMethodSummary::summaryName()].erase(method(Drop));

    AnalysisDriver Driver(std::move(LU));
    auto WPAOrErr = Driver.run<VirtualMethodFamilyAnalysisResult>();
    ASSERT_THAT_EXPECTED(WPAOrErr, llvm::Succeeded());
    WPA = std::move(*WPAOrErr);
    auto ROrErr = WPA.get<VirtualMethodFamilyAnalysisResult>();
    ASSERT_THAT_EXPECTED(ROrErr, llvm::Succeeded());
    R = &*ROrErr;
  }

  EntityId param(llvm::StringRef NameOrSignature, unsigned Index = 0) {
    return require(entityIdOf(AST.findParam(NameOrSignature, Index)),
                   NameOrSignature);
  }

  EntityId ret(llvm::StringRef NameOrSignature) {
    return require(returnEntityIdOf(AST.fn(NameOrSignature)), NameOrSignature);
  }

  const VirtualMethodFamilyAnalysisResult &result() const { return *R; }

  /// The result without its method families.
  VirtualMethodFamilyAnalysisResult slots() const {
    VirtualMethodFamilyAnalysisResult Slots = *R;
    Slots.MethodFamilies.clear();
    return Slots;
  }

  EntityId method(llvm::StringRef NameOrSignature) {
    return require(entityIdOf(AST.fn(NameOrSignature)), NameOrSignature);
  }

private:
  // EntityId has no default constructor, so report the miss and fall back to
  // an arbitrary id; the ADD_FAILURE() above makes the test fail regardless.
  EntityId require(std::optional<EntityId> Id, llvm::StringRef QualifiedName) {
    if (Id)
      return *Id;
    ADD_FAILURE() << "no entity extracted for '" << QualifiedName << "'";
    const auto &Entities = getEntities(getIdTable(tuSummary()));
    if (!Entities.empty())
      return Entities.begin()->second;
    return getIdTable(tuSummary()).getId(EntityName("<missing>", "", {}));
  }

  WPASuite WPA = makeWPASuite();
  const VirtualMethodFamilyAnalysisResult *R = nullptr;
};

static VirtualMethodFamilyAnalysisResult
createResult(llvm::ArrayRef<std::pair<EntityId, EntityId>> Entries) {
  VirtualMethodFamilyAnalysisResult Res;
  Res.RetAndParamData.insert(Entries.begin(), Entries.end());
  return Res;
}

TEST_F(VirtualMethodFamilyAnalysisTest, ChainOneFamily) {
  // Base <- Mid <- Der
  analyze(R"cpp(
    struct Base {
      virtual void foo(int *p);
    };
    struct Mid : Base {
      void foo(int *p) override;
    };
    struct Der : Mid {
      void foo(int *p) override;
    };
  )cpp");

  EntityId BaseFooP = param("Base::foo");
  EntityId MidFooP = param("Mid::foo");
  EntityId DerFooP = param("Der::foo");

  EntityId BaseFooR = ret("Base::foo");
  EntityId MidFooR = ret("Mid::foo");
  EntityId DerFooR = ret("Der::foo");

  EXPECT_EQ(slots(), createResult({
                         // Params
                         {BaseFooP, /*FamilyId=*/BaseFooP},
                         {MidFooP, /*FamilyId=*/BaseFooP},
                         {DerFooP, /*FamilyId=*/BaseFooP},
                         // Returns
                         {BaseFooR, /*FamilyId=*/BaseFooR},
                         {MidFooR, /*FamilyId=*/BaseFooR},
                         {DerFooR, /*FamilyId=*/BaseFooR},
                     }))
      << legend();
}

// Unrelated multiple inheritance: D::f overrides both {A::f, B::f}.
// The joining overrider bridges the two roots into a single family.

TEST_F(VirtualMethodFamilyAnalysisTest, UnrelatedMultipleInheritanceMerges) {
  // Base1 <--
  //          |-- Der
  // Base2 <--
  analyze(R"cpp(
    struct Base1 {
      virtual void foo(int *p);
    };
    struct Base2 {
      virtual void foo(int *p);
    };
    struct Der : Base1, Base2 {
      void foo(int *p) override;
    };
  )cpp");

  EntityId Base1FooP = param("Base1::foo");
  EntityId Base2FooP = param("Base2::foo");
  EntityId DerFooP = param("Der::foo");

  EntityId Base1FooR = ret("Base1::foo");
  EntityId Base2FooR = ret("Base2::foo");
  EntityId DerFooR = ret("Der::foo");

  EXPECT_EQ(slots(), createResult({
                         // Params
                         {Base1FooP, /*FamilyId=*/Base1FooP},
                         {Base2FooP, /*FamilyId=*/Base1FooP},
                         {DerFooP, /*FamilyId=*/Base1FooP},
                         // Returns
                         {Base1FooR, /*FamilyId=*/Base1FooR},
                         {Base2FooR, /*FamilyId=*/Base1FooR},
                         {DerFooR, /*FamilyId=*/Base1FooR},
                     }))
      << legend();
}

// Overloads have different vtable slots, thus they need to be treated separate.
TEST_F(VirtualMethodFamilyAnalysisTest, OverloadsNotMerged) {
  // Base <- Der
  analyze(R"cpp(
    struct Base {
      virtual void foo(int *p);  // <-- later gets overridden
      virtual void foo(char *p); // <-- unrelated overload
    };
    struct Der : Base {
      void foo(int *p) override;
    };
  )cpp");

  EntityId BaseFooIntP = param("Base::foo(int *)");
  EntityId DerFooP = param("Der::foo");

  EntityId BaseFooIntR = ret("Base::foo(int *)");
  EntityId DerFooR = ret("Der::foo");

  const auto Expected = createResult({
      // Params
      {BaseFooIntP, /*FamilyId=*/BaseFooIntP},
      {DerFooP, /*FamilyId=*/BaseFooIntP},
      // Returns
      {BaseFooIntR, /*FamilyId=*/BaseFooIntR},
      {DerFooR, /*FamilyId=*/BaseFooIntR},
  });
  // "Base::foo(char *)" is not mentioned because that is not overridden by
  // anyone.
  EXPECT_EQ(slots(), Expected) << legend();
}

// Covariant returns have the same family.
TEST_F(VirtualMethodFamilyAnalysisTest, CovariantReturnUnifiesReturnSlots) {
  // Base <- Der
  analyze(R"cpp(
    struct Base {
      virtual Base *clone();
    };
    struct Der : Base {
      Der *clone() override; // <-- has covariant return type
    };
  )cpp");

  EntityId BaseCloneR = ret("Base::clone");
  EntityId DerCloneR = ret("Der::clone");

  EXPECT_EQ(slots(), createResult({
                         {BaseCloneR, /*FamilyId=*/BaseCloneR},
                         {DerCloneR, /*FamilyId=*/BaseCloneR},
                     }))
      << legend();
}

TEST_F(VirtualMethodFamilyAnalysisTest, DiamondOneFamily) {
  //    Base      //
  //   /    \     //
  // Left  Right  //
  //   \    /     //
  //    Dia       //
  analyze(R"cpp(
    struct Base {
      virtual void foo(int *p);
    };
    struct Left : Base {
      void foo(int *p) override;
    };
    struct Right : Base {
      void foo(int *p) override;
    };
    struct Dia : Left, Right {
      void foo(int *p) override;
    };
  )cpp");

  EntityId BaseFooP = param("Base::foo");
  EntityId LeftFooP = param("Left::foo");
  EntityId RightFooP = param("Right::foo");
  EntityId DiaFooP = param("Dia::foo");

  EntityId BaseFooR = ret("Base::foo");
  EntityId LeftFooR = ret("Left::foo");
  EntityId RightFooR = ret("Right::foo");
  EntityId DiaFooR = ret("Dia::foo");

  EXPECT_EQ(slots(), createResult({
                         // Params
                         {BaseFooP, /*FamilyId=*/BaseFooP},
                         {LeftFooP, /*FamilyId=*/BaseFooP},
                         {RightFooP, /*FamilyId=*/BaseFooP},
                         {DiaFooP, /*FamilyId=*/BaseFooP},
                         // Returns
                         {BaseFooR, /*FamilyId=*/BaseFooR},
                         {LeftFooR, /*FamilyId=*/BaseFooR},
                         {RightFooR, /*FamilyId=*/BaseFooR},
                         {DiaFooR, /*FamilyId=*/BaseFooR},
                     }))
      << legend();
}

TEST_F(VirtualMethodFamilyAnalysisTest, NoFamilies) {
  analyze(R"cpp(
    struct A {
      virtual void f(int *p);
    };
  )cpp");
  // No methods are overridden => empty map.
  EXPECT_EQ(slots(), createResult({})) << legend();
  // The method is a family of its own.
  EntityId F = method("A::f");
  EXPECT_EQ(result().MethodFamilies.at(F), F) << legend();
}

TEST_F(VirtualMethodFamilyAnalysisTest, MethodFamilies) {
  // Base <- Der, Other unrelated, and methods without parameters or returns.
  analyze(R"cpp(
    struct Base {
      virtual void foo();
    };
    struct Der : Base {
      void foo() override;
    };
    struct Other {
      virtual void foo();
    };
  )cpp");

  EntityId BaseFoo = method("Base::foo");
  EntityId DerFoo = method("Der::foo");
  EntityId OtherFoo = method("Other::foo");
  EXPECT_EQ(result().MethodFamilies.size(), 3u) << legend();
  EXPECT_EQ(result().MethodFamilies.at(DerFoo),
            result().MethodFamilies.at(BaseFoo))
      << legend();
  EXPECT_EQ(result().MethodFamilies.at(BaseFoo), std::min(BaseFoo, DerFoo))
      << legend();
  EXPECT_EQ(result().MethodFamilies.at(OtherFoo), OtherFoo) << legend();
}

TEST_F(VirtualMethodFamilyAnalysisTest, PrintsMethodsWithoutSlots) {
  analyze(R"cpp(
    struct A {
      virtual void f();
    };
  )cpp");
  std::string Str;
  llvm::raw_string_ostream(Str) << result();
  EXPECT_NE(Str.find("methods {"), std::string::npos) << Str;
}

TEST_F(VirtualMethodFamilyAnalysisTest, OverriddenMethodWithoutSummary) {
  // A method may have no summary, e.g. when one of its parameters has no
  // entity; the methods overriding it are still in its family.
  analyze(R"cpp(
    struct Base {
      virtual void f(int *p);
    };
    struct Der : Base {
      void f(int *p) override;
    };
  )cpp",
          /*Drop=*/"Base::f");
  EXPECT_EQ(result().MethodFamilies.at(method("Der::f")),
            result().MethodFamilies.at(method("Base::f")))
      << legend();
}

} // namespace
