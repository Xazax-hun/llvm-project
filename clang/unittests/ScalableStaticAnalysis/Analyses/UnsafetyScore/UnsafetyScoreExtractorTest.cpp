//===- UnsafetyScoreExtractorTest.cpp -------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "TestFixture.h"
#include "clang/AST/ASTContext.h"
#include "clang/ASTMatchers/ASTMatchFinder.h"
#include "clang/ASTMatchers/ASTMatchers.h"
#include "clang/Basic/CodeGenOptions.h"
#include "clang/Frontend/ASTUnit.h"
#include "clang/Frontend/SSAFOptions.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScoreReport.h"
#include "clang/ScalableStaticAnalysis/Core/ASTEntityMapping.h"
#include "clang/ScalableStaticAnalysis/Core/Model/EntityIdTable.h"
#include "clang/ScalableStaticAnalysis/Core/Model/EntityName.h"
#include "clang/ScalableStaticAnalysis/Core/TUSummary/ExtractorRegistry.h"
#include "clang/ScalableStaticAnalysis/Core/TUSummary/TUSummary.h"
#include "clang/ScalableStaticAnalysis/Core/TUSummary/TUSummaryBuilder.h"
#include "clang/Tooling/Tooling.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/FormatVariadic.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include <map>
#include <set>

using namespace clang;
using namespace ssaf;
using testing::Contains;
using testing::ElementsAre;
using testing::IsEmpty;
using testing::IsSupersetOf;
using testing::UnorderedElementsAre;

namespace {

AST_MATCHER(FunctionDecl, isPrimaryTemplate) {
  return Node.getDescribedFunctionTemplate() != nullptr;
}

struct UnsafetyScoreExtractorTest : TestFixture {
  /// The mock standard library the tests map is under `/sys`, which is a
  /// system root: system code is code under a root, whatever clang says.
  UnsafetyScoreExtractorTest() { Opts.UnsafetySystemRoots = {"/sys"}; }

  SSAFOptions Opts;
  TUSummary Summary{
      llvm::Triple("arm64-apple-macosx"),
      BuildNamespace(BuildNamespaceKind::CompilationUnit, "Mock.cpp")};
  TUSummaryBuilder Builder{Summary, Opts};
  std::unique_ptr<ASTUnit> AST;
  /// The code generation options of the compilation, when the test sets them
  /// with \c compiled(): no sanitizer recovers.
  CodeGenOptions CodeGenOpts;

  void compiled() { Builder.setCodeGenOptions(&CodeGenOpts); }

  /// Whether the builder is given the preprocessor of the AST, as it is when
  /// the AST is being compiled.
  bool WithPreprocessor = false;

  /// Extracts \p Code, the main file "input.cc". The code a line marker
  /// enters as a system header (`# 1 "system.h" 3`), up to the marker
  /// returning to "input.cc", is moved to a file of that name under the
  /// system root `/sys` (and still a system header for clang), included
  /// where it was: a line marker does not make system code. The main file keeps
  /// its lines (the obligations are located by them, not by what line markers
  /// say).
  void extract(StringRef Code, std::vector<std::string> Args = {"-std=c++20"}) {
    std::string Main;
    tooling::FileContentMappings Files;
    bool InSystem = false;
    llvm::SmallVector<StringRef> Lines;
    Code.split(Lines, '\n');
    for (StringRef Line : Lines) {
      auto [Name, Flags] = Line.split('"').second.split('"');
      if (Line.starts_with("# ") && !Name.empty()) {
        if (!InSystem && llvm::is_contained(llvm::split(Flags, ' '), "3")) {
          InSystem = true;
          Files.push_back(
              {("/sys/" + Name).str(), "#pragma clang system_header\n"});
          Main += "#include \"/sys/" + Name.str() + "\"\n";
          continue;
        }
        if (InSystem) {
          // The only line marker a system block may have is the one
          // returning to the main file.
          EXPECT_EQ(Name, "input.cc")
              << "line marker in a system block: " << Line.str();
          InSystem = false;
          Main += "\n";
          continue;
        }
      }
      if (InSystem)
        Files.back().second += Line.str() + "\n";
      Main += InSystem ? "\n" : Line.str() + "\n";
    }
    AST = tooling::buildASTFromCodeWithArgs(
        Main, Args, "input.cc", "clang-tool",
        std::make_shared<PCHContainerOperations>(),
        tooling::getClangStripDependencyFileAdjuster(), Files);
    ASSERT_TRUE(AST);
    if (WithPreprocessor)
      Builder.setPreprocessor(&AST->getPreprocessor());
    auto Extractor =
        makeTUSummaryExtractor(UnsafetyScoreEntitySummary::Name.str(), Builder);
    ASSERT_TRUE(Extractor);
    Extractor->HandleTranslationUnit(AST->getASTContext());
  }

  /// \returns the non-template declaration named \p Name.
  const NamedDecl *declNamed(StringRef Name) {
    using namespace ast_matchers;
    auto Matches =
        match(namedDecl(hasName(Name),
                        unless(anyOf(isImplicit(), functionTemplateDecl(),
                                     functionDecl(isPrimaryTemplate()))))
                  .bind("d"),
              AST->getASTContext());
    if (Matches.empty()) {
      ADD_FAILURE() << "no declaration named " << Name.str();
      return nullptr;
    }
    return Matches[0].getNodeAs<NamedDecl>("d");
  }

  /// \returns the summary of \p D, if it has one.
  /// \returns what the translation unit records once (in the summary of its
  /// marker entity), if it did.
  const TranslationUnitFacts *translationUnitFacts() {
    auto &Entities = getEntities(getIdTable(Summary));
    auto IdIt = Entities.find(EntityName(TranslationUnitMarkerUSR, "", {}));
    if (IdIt == Entities.end())
      return nullptr;
    auto &Data = getData(Summary)[UnsafetyScoreEntitySummary::summaryName()];
    auto It = Data.find(IdIt->second);
    if (It == Data.end())
      return nullptr;
    const auto &S =
        static_cast<const UnsafetyScoreEntitySummary &>(*It->second);
    return S.TranslationUnit ? &*S.TranslationUnit : nullptr;
  }

  /// \returns the name reports give the entity \p Id, decoded from its USR.
  std::string readableNameOf(EntityId Id) {
    for (const auto &[Name, EntityIdOfName] : getEntities(getIdTable(Summary)))
      if (EntityIdOfName == Id)
        return getReadableNameFromUSR(Name.getUSR(), Name.getSuffix());
    ADD_FAILURE() << "no entity name";
    return "";
  }

  const UnsafetyScoreEntitySummary *summaryOf(const NamedDecl *D) {
    if (!D)
      return nullptr;
    std::optional<EntityName> EN = getEntityName(D);
    if (!EN) {
      ADD_FAILURE() << "no entity name for " << D->getNameAsString();
      return nullptr;
    }
    auto &Entities = getEntities(getIdTable(Summary));
    auto IdIt = Entities.find(*EN);
    if (IdIt == Entities.end())
      return nullptr;
    auto &Data = getData(Summary)[UnsafetyScoreEntitySummary::summaryName()];
    auto It = Data.find(IdIt->second);
    if (It == Data.end())
      return nullptr;
    return &static_cast<const UnsafetyScoreEntitySummary &>(*It->second);
  }

  /// \returns the qualified name of the function \p Id stands for.
  std::string nameOf(EntityId Id) {
    using namespace ast_matchers;
    auto &Entities = getEntities(getIdTable(Summary));
    for (const auto &M :
         match(functionDecl().bind("f"), AST->getASTContext())) {
      const auto *FD = M.getNodeAs<FunctionDecl>("f");
      std::optional<EntityName> EN = getEntityName(FD);
      if (!EN)
        continue;
      auto It = Entities.find(*EN);
      if (It != Entities.end() && It->second == Id)
        return FD->getQualifiedNameAsString();
    }
    return "?";
  }

  /// \returns the obligations of the non-template entity named \p Name as
  /// "category@line:column", followed by "#ordinal" when it is not zero, by
  /// "=mechanism" when the obligation is discharged (or "=opaque" for those
  /// exported so, and ":param" when it is exported for
  /// a parameter, ":this" for the implicit object), and by "?if:mechanism"
  /// for each conditional mechanism.
  std::vector<std::string> obligationsOf(StringRef Name) {
    return obligationsOf(declNamed(Name));
  }

  static std::string paramString(unsigned Param) {
    return Param == ImplicitObjectParam ? "this" : std::to_string(Param);
  }

  static std::string toTestString(const Obligation &O) {
    std::string Str =
        llvm::formatv("{0}@{1}:{2}", toString(O.Category), O.Line, O.Column);
    if (O.Ordinal)
      Str += "#" + std::to_string(O.Ordinal);
    if (O.By == Mechanism::Exported && O.Export != ExportKind::Argument)
      Str += "=" + toString(O.Export).str();
    else if (O.By != Mechanism::None)
      Str += "=" + toString(O.By).str();
    if (O.Param)
      Str += ":" + paramString(*O.Param);
    for (const ConditionalVerdict &C : O.Conditional)
      Str += "?if:" + toString(C.By).str();
    return Str;
  }

  /// \returns how many distinct expansion keys (none counts as one) the
  /// obligations of the entity named \p Name have.
  size_t expansionsOf(StringRef Name) {
    std::set<uint64_t> Keys;
    if (const UnsafetyScoreEntitySummary *S = summaryOf(declNamed(Name)))
      for (const Obligation &O : S->Obligations)
        Keys.insert(O.Expansion);
    return Keys.size();
  }

  /// \returns the annotations of the definition of \p Name, as
  /// "kind:param=trusted", or "kind:param=" and why it is not trusted.
  std::vector<std::string> annotationsOf(StringRef Name) {
    std::vector<std::string> Result;
    if (const UnsafetyScoreEntitySummary *S = summaryOf(declNamed(Name)))
      if (S->Definition)
        for (const CheckedAnnotation &A : S->Definition->Annotations)
          Result.push_back(toString(A.Kind).str() + ":" + paramString(A.Param) +
                           "=" + (A.Trusted ? "trusted" : A.Reason));
    return Result;
  }

  /// \returns what the arguments of the calls of \p Name whose callee may
  /// not be known pass (CallArgument::IfUnknown), each as
  /// "callee:param=kind" ("indirect" without a callee), followed by
  /// ",noescape" if a `noescape` is trusted for it, and by the facts of
  /// callsOf that decide what it is charged.
  std::vector<std::string> unresolvedOf(StringRef Name) {
    std::vector<std::string> Result;
    if (const UnsafetyScoreEntitySummary *S = summaryOf(declNamed(Name)))
      for (const CallSite &C : S->Calls)
        for (const CallArgument &A : C.Arguments) {
          if (!A.IfUnknown)
            continue;
          std::string Str = (C.Callee ? nameOf(*C.Callee) : "indirect") + ":" +
                            paramString(A.Param) + "=" +
                            toString(*A.IfUnknown).str();
          if (A.NoEscape)
            Str += ",noescape";
          for (const std::string &F : factsOf(A))
            if (!StringRef(F).starts_with("forwards") &&
                !StringRef(F).starts_with("opaque") &&
                !StringRef(F).starts_with("local:"))
              Str += "," + F;
          Result.push_back(Str);
        }
    return Result;
  }

  /// \returns the obligations of the entity named \p Name that trust a
  /// declaration unchecked (Mechanism::UncheckedAnnotation), or the
  /// `lifetimebound` annotations of a callee (an Argument export relying on
  /// them), as "category@line:column" followed by
  /// the declaration they trust, as the summary records it
  /// (TrustedDeclarations): "name@line:column"; and likewise the arguments
  /// of its calls whose `noescape` is trusted unchecked
  /// (CallArgument::NoEscape), as "escape@line:column" of the call.
  /// \returns the reported uses of \p Name: "kind@line:column[#ordinal]".
  std::vector<std::string> reportedOf(StringRef Name) {
    std::vector<std::string> Result;
    if (const UnsafetyScoreEntitySummary *S = summaryOf(declNamed(Name)))
      for (const Obligation &O : S->Obligations)
        if (O.Reported != ReportedUse::None)
          Result.push_back(llvm::formatv(
              "{0}@{1}:{2}{3}", toString(O.Reported), O.Line, O.Column,
              O.Ordinal ? "#" + std::to_string(O.Ordinal) : ""));
    return Result;
  }

  std::vector<std::string> trustsOf(StringRef Name) {
    std::vector<std::string> Result;
    const UnsafetyScoreEntitySummary *S = summaryOf(declNamed(Name));
    if (!S)
      return Result;
    auto DeclOf = [&](std::optional<EntityId> Id) {
      std::string Decl = "?";
      for (const TrustedDeclaration &D : S->TrustedDeclarations)
        if (Id && D.Decl == *Id)
          Decl = llvm::formatv("{0}@{1}:{2}",
                               D.Name.empty() ? readableNameOf(D.Decl) : D.Name,
                               D.At.Line, D.At.Column);
      return Decl;
    };
    for (const Obligation &O : S->Obligations)
      if (O.By == Mechanism::UncheckedAnnotation ||
          (O.By == Mechanism::Exported && O.Trusts))
        Result.push_back(llvm::formatv("{0}@{1}:{2} {3}", toString(O.Category),
                                       O.Line, O.Column, DeclOf(O.Trusts)));
    for (const CallSite &C : S->Calls)
      for (const CallArgument &A : C.Arguments)
        if (A.NoEscape)
          Result.push_back(llvm::formatv("escape@{0}:{1} {2}", C.Line, C.Column,
                                         DeclOf(A.NoEscape)));
    return Result;
  }

  /// \returns the obligations the entity named \p Name exports without a
  /// location (ExportedFor), as "param:slot".
  std::vector<std::string> exportedForOf(StringRef Name) {
    std::vector<std::string> Result;
    if (const UnsafetyScoreEntitySummary *S = summaryOf(declNamed(Name)))
      for (const auto &[Param, Row] : S->ExportedFor)
        for (unsigned I = 0; I < ExportCounts::NumSlots; ++I)
          if (Row[ExportCounts::Slot(I)])
            Result.push_back(
                paramString(Param) + ":" +
                ExportCounts::getName(ExportCounts::Slot(I)).str());
    return Result;
  }

  std::vector<std::string> obligationsOf(const NamedDecl *D) {
    std::vector<std::string> Result;
    if (const UnsafetyScoreEntitySummary *S = summaryOf(D))
      for (const Obligation &O : S->Obligations)
        Result.push_back(toTestString(O));
    return Result;
  }

  /// \returns the calls of the entity named \p Name as
  /// "kind:callee@line:column" ("indirect@line:column" without a callee),
  /// followed by "#ordinal" when it is not zero, and by
  /// " param:facts" for each argument about which something is known, where
  /// the facts are a comma-separated list of "non-null" or "null-trapped",
  /// "live", "if:mechanism", "static" and
  /// "forwards=k" (with "this" for the implicit object), or "opaque=k" for
  /// an argument only computed from parameter k (CallArgument::ForwardsOpaque),
  /// prefixed with "local:" for one that may also be a value of the caller's
  /// own (ForwardsLocal).
  std::vector<std::string> callsOf(StringRef Name) {
    std::vector<std::string> Result;
    const UnsafetyScoreEntitySummary *S = summaryOf(declNamed(Name));
    if (!S)
      return Result;
    for (const CallSite &C : S->Calls) {
      std::string Str = toString(C.Kind).str();
      if (C.Callee)
        Str += ":" + nameOf(*C.Callee);
      Str += llvm::formatv("@{0}:{1}", C.Line, C.Column).str();
      if (C.Ordinal)
        Str += "#" + std::to_string(C.Ordinal);
      // What an argument passes a callee that may not be known is listed
      // by unresolvedOf.
      for (const CallArgument &A : C.Arguments)
        if (std::vector<std::string> Facts = factsOf(A); !Facts.empty())
          Str += " " + paramString(A.Param) + ":" + llvm::join(Facts, ",");
      Result.push_back(Str);
    }
    return Result;
  }

  static std::vector<std::string> factsOf(const CallArgument &A) {
    std::vector<std::string> Facts;
    if (A.Lifetime == Mechanism::LifetimeSafety)
      Facts.push_back("live");
    else if (A.Lifetime == Mechanism::StaticStorage)
      Facts.push_back("live:static");
    else if (A.Lifetime == Mechanism::WebKitBorrow)
      Facts.push_back("live:borrow");
    else if (A.Lifetime == Mechanism::ObjCArc)
      Facts.push_back("live:objc-arc");
    else if (A.Lifetime == Mechanism::GcManaged)
      Facts.push_back("live:gc-managed");
    else if (A.Lifetime == Mechanism::OwnerInvariant)
      Facts.push_back("live:owner");
    for (const ConditionalVerdict &V : A.Conditional)
      Facts.push_back("if:" + toString(V.By).str());
    if (A.Escape == Mechanism::StaticStorage)
      Facts.push_back("static");
    if (A.Into == Mechanism::OwnStorage)
      Facts.push_back("own");
    if (A.Forwards)
      Facts.push_back(std::string(A.ForwardsLocal ? "local:" : "") +
                      (A.ForwardsOpaque ? "opaque=" : "forwards=") +
                      paramString(*A.Forwards));
    return Facts;
  }

  /// \returns the qualified names of the functions whose address the entity
  /// named \p Name takes.
  std::vector<std::string> addressTakenOf(StringRef Name) {
    std::vector<std::string> Result;
    if (const UnsafetyScoreEntitySummary *S = summaryOf(declNamed(Name)))
      for (EntityId Id : S->AddressTaken)
        Result.push_back(nameOf(Id));
    return Result;
  }

  /// \returns the name, with its template arguments, of the class \p Id
  /// stands for.
  std::string classNameOf(EntityId Id) {
    using namespace ast_matchers;
    auto &Entities = getEntities(getIdTable(Summary));
    for (const auto &M :
         match(cxxRecordDecl().bind("r"), AST->getASTContext())) {
      const auto *RD = M.getNodeAs<CXXRecordDecl>("r");
      std::optional<EntityName> EN = getEntityName(RD);
      if (!EN)
        continue;
      auto It = Entities.find(*EN);
      if (It == Entities.end() || It->second != Id)
        continue;
      std::string Name;
      llvm::raw_string_ostream OS(Name);
      RD->getNameForDiagnostic(OS, AST->getASTContext().getPrintingPolicy(),
                               /*Qualified=*/true);
      return Name;
    }
    return "?";
  }

  /// \returns the obligations of every contributor decided by trusting an
  /// owner class, as "category@line:column class", with the class they
  /// trust (Obligation::Trusts; "std" for an Escape obligation a standard
  /// smart pointer discharges, which names none), and likewise the
  /// arguments of the calls whose Lifetime obligations it decides
  /// (CallArgument::Owner), as "argument@line:column class" of the call.
  std::vector<std::string> ownerInvariantObligations() {
    std::vector<std::string> Result;
    for (const auto &[Id, S] :
         getData(Summary)[UnsafetyScoreEntitySummary::summaryName()])
      for (const Obligation &O :
           static_cast<const UnsafetyScoreEntitySummary &>(*S).Obligations) {
        bool OwnedEscape = O.By == Mechanism::OwnerInvariant &&
                           O.Category == ObligationCategory::Escape;
        if (!OwnedEscape)
          EXPECT_EQ(trustsAnnotation(O.By), O.Trusts.has_value());
        if (O.By == Mechanism::OwnerInvariant)
          Result.push_back(llvm::formatv("{0}@{1}:{2} {3}",
                                         toString(O.Category), O.Line, O.Column,
                                         O.Trusts      ? classNameOf(*O.Trusts)
                                         : OwnedEscape ? "std"
                                                       : "?")
                               .str());
      }
    for (const auto &[Id, S] :
         getData(Summary)[UnsafetyScoreEntitySummary::summaryName()])
      for (const CallSite &C :
           static_cast<const UnsafetyScoreEntitySummary &>(*S).Calls)
        for (const CallArgument &A : C.Arguments) {
          EXPECT_EQ(A.Lifetime == Mechanism::OwnerInvariant,
                    A.Owner.has_value());
          if (A.Owner)
            Result.push_back(llvm::formatv("argument@{0}:{1} {2}", C.Line,
                                           C.Column, classNameOf(*A.Owner))
                                 .str());
        }
    return Result;
  }
};

TEST_F(UnsafetyScoreExtractorTest, Dereference) {
  extract(R"cpp(
int deref(int *p) {
  return *p;
}
)cpp");
  EXPECT_THAT(obligationsOf("deref"),
              UnorderedElementsAre("null@3:10", "lifetime@3:10=exported:0"));
}

TEST_F(UnsafetyScoreExtractorTest, DereferencesPlusOverflow) {
  extract(R"cpp(
int sum(int *p, int *d) {
  return *p + *d;
}
)cpp");
  EXPECT_THAT(obligationsOf("sum"),
              UnorderedElementsAre("null@3:10", "lifetime@3:10=exported:0",
                                   "null@3:15", "lifetime@3:15=exported:1",
                                   "overflow@3:13"));
}

TEST_F(UnsafetyScoreExtractorTest, MemberAccess) {
  extract(R"cpp(
struct S {
  unsigned x;
  unsigned self() { return x + this->x + (*this).x; }
};
unsigned viaPointer(S *s) {
  return s->x;
}
)cpp");
  // Accesses through `this` are charged where the member function is called.
  EXPECT_THAT(obligationsOf("self"), IsEmpty());
  EXPECT_THAT(obligationsOf("viaPointer"),
              UnorderedElementsAre("null@7:11", "lifetime@7:11=exported:0"));
}

TEST_F(UnsafetyScoreExtractorTest, Subscript) {
  extract(R"cpp(
int pointer(int *p, unsigned i) {
  return p[i];
}
int array(unsigned i) {
  int arr[4] = {};
  return arr[i] + *arr;
}
)cpp");
  EXPECT_THAT(obligationsOf("pointer"),
              UnorderedElementsAre("bounds@3:13=exported:0", "null@3:13",
                                   "lifetime@3:13=exported:0"));
  // An array is never null and lives as long as its name is in scope.
  EXPECT_THAT(obligationsOf("array"),
              UnorderedElementsAre("bounds@7:15", "overflow@7:17"));
}

TEST_F(UnsafetyScoreExtractorTest, PointerArithmetic) {
  extract(R"cpp(
long arith(int *p, int *q) {
  p = p + 1;
  ++p;
  p += 2;
  return p - q;
}
)cpp");
  // The first Bounds obligation of p is exported, the others are charged in
  // the body.
  EXPECT_THAT(obligationsOf("arith"),
              UnorderedElementsAre("bounds@3:9=exported:0", "bounds@4:3",
                                   "bounds@5:5", "bounds@6:12"));
}

TEST_F(UnsafetyScoreExtractorTest, SignedOverflow) {
  extract(R"cpp(
void overflow(int i, unsigned u, short s, short t, char c) {
  i = i * 2;
  u = u + 1;
  ++s;
  c--;
  ++i;
  i = -i;
  s += 1;
  u = -u;
  i = s * t;
  i = i + 1;
}
)cpp");
  // Unsigned arithmetic does not overflow, and neither does arithmetic on
  // values too narrow to overflow int after promotion.
  EXPECT_THAT(obligationsOf("overflow"),
              UnorderedElementsAre("overflow@3:9", "overflow@7:3",
                                   "overflow@8:7", "overflow@12:9"));
}

TEST_F(UnsafetyScoreExtractorTest, NarrowOperands) {
  extract(R"cpp(
struct BitField { int x : 3; };
void narrow(unsigned short us, BitField bf, bool b, long long ll) {
  int i = us * us;
  i = bf.x * bf.x;
  bf.x++;
  i = b + b;
  ll++;
}
)cpp");
  // `us * us` may exceed INT_MAX; a 3-bit field squared may not.
  EXPECT_THAT(obligationsOf("narrow"),
              UnorderedElementsAre("overflow@4:14", "overflow@8:5"));
}

TEST_F(UnsafetyScoreExtractorTest, DivisionAndShift) {
  extract(R"cpp(
void div(int i, int j, unsigned u, double d) {
  i = i / j;
  u %= u;
  d = d / 0.0;
  u = u << i;
  i = i / 3;
  i = i % -1;
  i = i / 0;
  u = u << 3;
  u = u << 32;
  i = i >> 31;
}
)cpp");
  // A constant operand rules out the cases it cannot produce.
  EXPECT_THAT(obligationsOf("div"),
              UnorderedElementsAre("div-by-zero@3:9", "overflow@3:9",
                                   "div-by-zero@4:5", "shift@6:9",
                                   "overflow@8:9", "div-by-zero@9:9",
                                   "shift@11:9"));
}

TEST_F(UnsafetyScoreExtractorTest, DivisorsCheckedAgainstZero) {
  extract(R"cpp(
int checks(int a, int b, unsigned u) {
  int r = 0;
  if (b != 0) r += a / b;
  if (!b) return r;
  r += a % b;
  r += u > 0 ? a / u : 0;
  return r;
}
int others(int a, int b, int c) {
  int r = b == 0 ? 0 : a / b;
  if (0 > c || c < 0) r += a / c;
  if (__builtin_expect(c, 1)) r += a / c;
  return r;
}
int divided(int a, int b) { return a / b + a % b; }
int assigned(int a, int b) {
  int d = 4;
  int r = a / d;
  d = b;
  r += a / d;
  if (b) { d = b; r += a / d; }
  return r;
}
int changed(int a, int b, int *p) {
  int r = 0;
  if (b) {
    b = *p;
    r += a / b;
  }
  if (b >= 1) r += a / b;
  if (b) r /= b;
  return r;
}
int untracked(int a, int b, int c, int *s) {
  int r = 0;
  if (b) r += a / b;
  int *q = &b;
  if (c) r += a / c;
  ++c;
  if (s[0]) r += a / s[0];
  return r;
}
void block(int a, int b) {
  if (b) ^{ (void)(a / b); }();
}
int minimum(int a, int b) {
  if (b) return a / b;
  return 0;
}
)cpp",
          {"-fblocks"});
  auto DivByZero = [&](StringRef Fn) {
    std::vector<std::string> Out;
    for (const std::string &O : obligationsOf(Fn))
      if (StringRef(O).starts_with("div-by-zero"))
        Out.push_back(O);
    return Out;
  };
  // Checked on every path before the division, and nothing changes the
  // divisor in between: `if (b != 0)`, `if (!b) return`, `u > 0 ?`,
  // `b == 0 ?`, `c < 0` either way round, `__builtin_expect`.
  EXPECT_THAT(DivByZero("checks"),
              ElementsAre("div-by-zero@4:22=known-nonzero",
                          "div-by-zero@6:10=known-nonzero",
                          "div-by-zero@7:18=known-nonzero"));
  EXPECT_THAT(DivByZero("others"),
              ElementsAre("div-by-zero@11:26=known-nonzero",
                          "div-by-zero@12:30=known-nonzero",
                          "div-by-zero@13:38=known-nonzero"));
  // A division by b proves b nonzero after it.
  EXPECT_THAT(
      DivByZero("divided"),
      ElementsAre("div-by-zero@16:38", "div-by-zero@16:46=known-nonzero"));
  // A nonzero constant, or a variable known to be nonzero, assigned.
  EXPECT_THAT(DivByZero("assigned"),
              ElementsAre("div-by-zero@19:13=known-nonzero",
                          "div-by-zero@21:10",
                          "div-by-zero@22:26=known-nonzero"));
  // An assignment in between, or a test the analysis does not read
  // (`b >= 1`); a compound division is credited.
  EXPECT_THAT(DivByZero("changed"),
              ElementsAre("div-by-zero@29:12", "div-by-zero@31:22",
                          "div-by-zero@32:12=known-nonzero"));
  // A variable whose address is taken or that is incremented, an element of
  // an array, and a block are not followed.
  EXPECT_THAT(DivByZero("untracked"),
              ElementsAre("div-by-zero@37:17", "div-by-zero@39:17",
                          "div-by-zero@41:20"));
  EXPECT_THAT(DivByZero("block"), ElementsAre("div-by-zero@45:22"));
  // INT_MIN / -1 stays an overflow obligation.
  EXPECT_THAT(obligationsOf("minimum"),
              UnorderedElementsAre("div-by-zero@48:19=known-nonzero",
                                   "overflow@48:19"));
}

TEST_F(UnsafetyScoreExtractorTest, DivisorsConvertedOrJumpedOver) {
  extract(R"cpp(
int narrowed(int a, int b) {
  if (b) {
    char c = b;
    return a / c;
  }
  return 0;
}
int widened(int a, short s) {
  if (s) {
    long l = s;
    return a / l;
  }
  return 0;
}
int lambda(int a, int b) {
  auto reset = [&] { b = 0; };
  if (b) {
    reset();
    return a / b;
  }
  return 0;
}
int jumped(int a, int b) {
  if (!b) goto out;
  return a / b;
out:
  return 0;
}
enum E { Zero, One };
int enumerated(int a, E e) {
  if (e) return a / e;
  return 0;
}
)cpp");
  auto DivByZero = [&](StringRef Fn) {
    std::vector<std::string> Out;
    for (const std::string &O : obligationsOf(Fn))
      if (StringRef(O).starts_with("div-by-zero"))
        Out.push_back(O);
    return Out;
  };
  // Converting a nonzero integer to a narrower type may give 0; to a wider
  // one, it does not.
  EXPECT_THAT(DivByZero("narrowed"), ElementsAre("div-by-zero@5:14"));
  EXPECT_THAT(DivByZero("widened"),
              ElementsAre("div-by-zero@12:14=known-nonzero"));
  // A lambda capturing the divisor by reference may change it.
  EXPECT_THAT(DivByZero("lambda"), ElementsAre("div-by-zero@20:14"));
  // The checks are followed over the control flow, a goto included.
  EXPECT_THAT(DivByZero("jumped"),
              ElementsAre("div-by-zero@26:12=known-nonzero"));
  // An unscoped enumeration is an integer like any other.
  EXPECT_THAT(DivByZero("enumerated"),
              ElementsAre("div-by-zero@32:19=known-nonzero"));
}

TEST_F(UnsafetyScoreExtractorTest, SignedLeftShiftBeforeCXX20) {
  extract(R"cpp(
int shl(int i) { return i << 3; }
)cpp",
          {"-std=c++17"});
  EXPECT_THAT(obligationsOf("shl"), ElementsAre("shift@2:27"));
}

TEST_F(UnsafetyScoreExtractorTest, Casts) {
  extract(R"cpp(
struct B { virtual ~B(); };
struct D : B {};
void casts(int *p, const int *cp, B *b, long l) {
  (void)reinterpret_cast<long *>(p);
  (void)static_cast<D *>(b);
  (void)const_cast<int *>(cp);
  (void)(int *)cp;
  (void)(int *)l;
  (void)(char *)p;
  (void)static_cast<void *>(p);
  (void)dynamic_cast<D *>(b);
  (void)static_cast<B *>(static_cast<D *>(nullptr));
  (void)const_cast<const int *>(p);
  (void)(unsigned *)p;
  (void)static_cast<D &>(*b);
}
)cpp");
  // What the callers pass decides what the casts of the parameters
  // convert: they are exported (see CastsOfParametersAreExported), the first
  // of each parameter; the others are charged in the body.
  EXPECT_THAT(obligationsOf("casts"),
              UnorderedElementsAre("cast@5:9=exported:0", "cast@6:9=exported:2",
                                   "cast@7:9=exported:1", "cast@8:9",
                                   "cast@9:9=opaque:3", "cast@16:9",
                                   "null@16:26", "lifetime@16:26=exported:2"));
}

TEST_F(UnsafetyScoreExtractorTest, ExcessCastsOfAParameterStayInTheBody) {
  extract(R"cpp(
struct A { int x, y; };
long many(A *a, A *b) {
  long r = reinterpret_cast<long *>(a)[0];
  r += reinterpret_cast<long *>(a)[1] + reinterpret_cast<long *>(b)[0];
  r += reinterpret_cast<int *>(a)[0] + reinterpret_cast<short *>(a)[0];
  return r;
}
)cpp");
  // No call decides a cast: each call pays one per parameter, the first in
  // source order, and the body the others.
  std::vector<std::string> Casts;
  for (const std::string &O : obligationsOf("many"))
    if (StringRef(O).starts_with("cast"))
      Casts.push_back(O);
  EXPECT_THAT(Casts, UnorderedElementsAre("cast@4:12=exported:0", "cast@5:8",
                                          "cast@5:41=exported:1", "cast@6:8",
                                          "cast@6:40"));
}

TEST_F(UnsafetyScoreExtractorTest, CastsAwayQualifiersAtAnyLevel) {
  extract(R"cpp(
const int carr[3] = {};
volatile int varr[2];
void quals(const int **cpp, int *const pc, volatile int *vp, const int *cp,
           int *p) {
  (void)const_cast<int **>(cpp);
  (void)const_cast<int *&>(pc);
  (void)(int *)carr;
  (void)const_cast<int *>(varr);
  (void)static_cast<volatile int *&&>(vp);
  (void)static_cast<const int *&&>(cp);
  (void)static_cast<const int *const *>(&p);
}
)cpp");
  // Casting away the const of the function's own copy of `pc` is not up to
  // the callers.
  EXPECT_THAT(obligationsOf("quals"),
              UnorderedElementsAre("cast@6:9=exported:0", "cast@7:9",
                                   "cast@8:9", "cast@9:9"));
}

TEST_F(UnsafetyScoreExtractorTest, FloatToIntConversion) {
  extract(R"cpp(
int conv(double d, float f, int i) {
  double e = f;
  i += 1.5;
  return d;
}
)cpp");
  // `i += 1.5` is computed in double and converted back.
  EXPECT_THAT(obligationsOf("conv"),
              UnorderedElementsAre("conversion@4:5", "conversion@5:10"));
}

TEST_F(UnsafetyScoreExtractorTest, UnevaluatedOperands) {
  extract(R"cpp(
namespace std { class type_info; }
struct NonPolymorphic {};
int unevaluated(int *p, NonPolymorphic *np) {
  decltype(*p + 1) x = 0;
  static_assert(sizeof(int) + 1 > 0);
  (void)typeid(*np);
  if constexpr (sizeof(int) < 2)
    return *p;
  bool b = noexcept(*p);
  return sizeof(*p) + alignof(int) + x * b;
}
)cpp");
  // Only `x * b` (computed in int) remains.
  EXPECT_THAT(obligationsOf("unevaluated"), ElementsAre("overflow@11:40"));
}

TEST_F(UnsafetyScoreExtractorTest, DeadCodeUnderConstantConditions) {
  extract(R"cpp(
void sink(void *);
static const bool verbose = false;
constexpr bool enabled = true;
void dead(long n, int *p) {
  if (verbose) sink((void *)n);
  if (0) sink((void *)n); else sink((char *)n);
  if (!enabled) sink((void *)n);
  if (enabled) sink((short *)n); else sink((void *)n);
  while (0) sink((void *)n);
  for (; false;) sink((void *)n);
  sink(verbose ? (void *)n : (long *)n);
  if (verbose && *p) sink(p);
  (void)(enabled || *p);
}
void live(long n, int *p, bool b) {
  if (b) sink((void *)n);
  while (b) sink((char *)n);
  sink(b ? (void *)n : p);
  (void)(b && *p);
}
)cpp");
  // What a constant condition skips is dead: `if`, `?:`, `while`, `for`,
  // and the right operand of `&&` and `||`.
  auto Kept = [&](StringRef Name) {
    std::vector<std::string> Kept;
    for (std::string &O : obligationsOf(Name))
      if (StringRef(O).starts_with("cast@") ||
          StringRef(O).starts_with("null@"))
        Kept.push_back(O);
    return Kept;
  };
  EXPECT_THAT(Kept("dead"), UnorderedElementsAre("cast@7:37=opaque:0",
                                                 "cast@9:21", "cast@12:30"));
  EXPECT_THAT(Kept("live"),
              UnorderedElementsAre("cast@17:15=opaque:0", "cast@18:18",
                                   "cast@19:12", "null@20:15"));
}

TEST_F(UnsafetyScoreExtractorTest, DeadCodeOnlyWhereNothingReachesIt) {
  extract(R"cpp(
void sink(void *);
long g;
int chains(int x) {
  (void)(x && false && *(int *)g);
  return (x && false) || *(short *)g;
}
void once() { do sink((long *)g); while (0); }
template <class T> void t1() { if (sizeof(T) != 1) sink((T **)g); }
void inst() { t1<char>(); t1<long>(); }
void jump(int x) {
  if (x) goto in;
  if (0) {
  in:
    sink((unsigned *)g);
  }
}
void cases(int x) {
  switch (x) {
    if (0) {
    case 1:
      sink((float *)g);
    }
  }
}
)cpp");
  auto Casts = [&](const NamedDecl *D) {
    std::vector<std::string> Casts;
    for (std::string &O : obligationsOf(D))
      if (StringRef(O).starts_with("cast@"))
        Casts.push_back(O);
    return Casts;
  };
  auto Named = [&](StringRef Name) { return Casts(declNamed(Name)); };
  // `x && false` is false whatever `x` is; `(x && false) || y` evaluates y.
  EXPECT_THAT(Named("chains"), ElementsAre("cast@6:27"));
  // The body of `do ... while (0)` runs once.
  EXPECT_THAT(Named("once"), ElementsAre("cast@8:23"));
  // A condition is folded in each specialization.
  auto T1 = [&](StringRef Arg) {
    using namespace ast_matchers;
    auto Matches = match(
        functionDecl(hasName("t1"), isTemplateInstantiation(),
                     hasTemplateArgument(0, refersToType(asString(Arg.str()))))
            .bind("d"),
        AST->getASTContext());
    EXPECT_EQ(Matches.size(), 1u);
    return Casts(Matches.empty() ? nullptr
                                 : Matches[0].getNodeAs<NamedDecl>("d"));
  };
  EXPECT_THAT(T1("char"), IsEmpty());
  EXPECT_THAT(T1("long"), ElementsAre("cast@9:57"));
  // A jump may reach a label or a case in code a constant condition skips.
  EXPECT_THAT(Named("jump"), ElementsAre("cast@15:10"));
  EXPECT_THAT(Named("cases"), ElementsAre("cast@22:12"));
}

TEST_F(UnsafetyScoreExtractorTest, MacroExpansionsCountSeparately) {
  extract(R"cpp(
#define TWICE(x) (*x + *x)
unsigned macro(unsigned *p, unsigned *q) {
  return TWICE(p) +
         TWICE(q);
}
)cpp");
  // The body of the macro is attributed to each expansion; the dereferences
  // of one expansion share a location and are told apart by their expansion
  // key, which tells where in the macro each comes from. The second
  // dereference of a pointer cannot be the first to find it null.
  EXPECT_THAT(obligationsOf("macro"),
              UnorderedElementsAre(
                  "null@4:10", "lifetime@4:10=exported:0",
                  "null@4:10=known-non-null", "lifetime@4:10=exported:0",
                  "null@5:10", "lifetime@5:10=exported:1",
                  "null@5:10=known-non-null", "lifetime@5:10=exported:1"));
  EXPECT_EQ(expansionsOf("macro"), 4u);
}

TEST_F(UnsafetyScoreExtractorTest, FunctionsDefinedByAMacro) {
  extract(R"cpp(
int *unknown();
#define FOR_EACH(M) M(a) M(b)
#define DEFINE(n) int n() { return *unknown(); }
FOR_EACH(DEFINE)
)cpp");
  // Each function has its own obligations at the location of the expansion:
  // their keys differ by expansion, not by ordinal.
  EXPECT_THAT(obligationsOf("a"),
              UnorderedElementsAre("null@5:10", "lifetime@5:10"));
  EXPECT_THAT(obligationsOf("b"),
              UnorderedElementsAre("null@5:10", "lifetime@5:10"));
  const UnsafetyScoreEntitySummary *A = summaryOf(declNamed("a"));
  const UnsafetyScoreEntitySummary *B = summaryOf(declNamed("b"));
  ASSERT_TRUE(A && B);
  EXPECT_NE(A->Obligations[0].Expansion, 0u);
  EXPECT_NE(A->Obligations[0].Expansion, B->Obligations[0].Expansion);
  EXPECT_NE(A->Definition->Expansion, B->Definition->Expansion);
}

TEST_F(UnsafetyScoreExtractorTest, Definitions) {
  extract(R"cpp(
int api(int *p) { return *p; }
static int internal(int *p) { return *p; }
inline int discardable(int *p) { return *p; }
namespace { int anonymous(int *p) { return *p; } }
template <class T> int instantiated(T *p) { return *p; }
int use(int *p) { return internal(p) + discardable(p) + anonymous(p) +
                         instantiated(p); }
struct S { virtual void v(); virtual void w(); };
void S::v() {}
)cpp");
  auto Visibility = [&](StringRef Name) -> std::string {
    const UnsafetyScoreEntitySummary *S = summaryOf(declNamed(Name));
    if (!S || !S->Definition)
      return "none";
    return llvm::formatv("{0}@{1}:{2}{3}", toString(S->Definition->Vis),
                         S->Definition->Line, S->Definition->Column,
                         S->Definition->Virtual ? " virtual" : "");
  };
  EXPECT_EQ(Visibility("api"), "external@2:5");
  EXPECT_EQ(Visibility("internal"), "internal@3:12");
  EXPECT_EQ(Visibility("discardable"), "discardable@4:12");
  EXPECT_EQ(Visibility("anonymous"), "internal@5:17");
  EXPECT_EQ(Visibility("instantiated"), "discardable@6:24");
  // A virtual method with a body has a summary even without obligations; a
  // declaration has none.
  EXPECT_EQ(Visibility("v"), "external@10:9 virtual");
  EXPECT_EQ(Visibility("w"), "none");
}

TEST_F(UnsafetyScoreExtractorTest, InlineFunctionsOfHeadersAreExternal) {
  AST = tooling::buildASTFromCodeWithArgs(
      R"cpp(
#include "api.h"
inline int local(int *p) { return *p; }
int use(int *p) { return shared(p) + hidden(p) + local(p) + tmpl(p) +
                         Box<int>().get(p) + tmpl<char>(nullptr); }
)cpp",
      {"-std=c++20"}, "input.cc", "clang-tool",
      std::make_shared<PCHContainerOperations>(),
      tooling::getClangStripDependencyFileAdjuster(),
      {{"api.h", "inline int shared(int *p) { return *p; }\n"
                 "__attribute__((visibility(\"hidden\"))) inline int "
                 "hidden(int *p) { return *p; }\n"
                 "template <class T> int tmpl(T *p) { return *p; }\n"
                 "template <> inline int tmpl(char *p) { return *p; }\n"
                 "template <class T> struct Box {\n"
                 "  int get(T *p) { return *p; }\n"
                 "};\n"}});
  ASSERT_TRUE(AST);
  auto Extractor =
      makeTUSummaryExtractor(UnsafetyScoreEntitySummary::Name.str(), Builder);
  Extractor->HandleTranslationUnit(AST->getASTContext());
  auto Visibility = [&](StringRef Name) -> std::string {
    const UnsafetyScoreEntitySummary *S = summaryOf(declNamed(Name));
    return S && S->Definition ? toString(S->Definition->Vis).str() : "none";
  };
  // Code outside the link unit including the header may call it, as an
  // external function; not one of the main file, nor a hidden one.
  EXPECT_EQ(Visibility("shared"), "external");
  EXPECT_EQ(Visibility("hidden"), "discardable");
  EXPECT_EQ(Visibility("local"), "discardable");
  // Nor an implicit instantiation: as many as the link unit has, the code
  // that includes the header instantiates its own. An explicit
  // specialization is an inline function.
  std::multiset<std::string> Visibilities;
  for (const auto &[Id, S] :
       getData(Summary)[UnsafetyScoreEntitySummary::summaryName()]) {
    const auto &U = static_cast<const UnsafetyScoreEntitySummary &>(*S);
    std::string Name = readableNameOf(Id);
    if ((Name == "tmpl" || Name == "Box::get") && U.Definition)
      Visibilities.insert(Name + "@" + std::to_string(U.Definition->Line) +
                          " " + toString(U.Definition->Vis).str());
  }
  EXPECT_EQ(Visibilities, (std::multiset<std::string>{"Box::get@6 discardable",
                                                      "tmpl@3 discardable",
                                                      "tmpl@4 external"}));
}

TEST_F(UnsafetyScoreExtractorTest, ReadableNames) {
  // Names, decoded from the USRs, without template arguments (even nested
  // classes) or parameters; whether entities have internal linkage.
  extract(R"cpp(
namespace WebCore {
struct Outer { struct Inner { int x; }; };
template <class T> struct Box { int get(int *p) { return *p; } };
int viaBox(int *p) { Box<Outer::Inner> b; return b.get(p); }
void withNested(Outer::Inner *in) { in->x = 1; }
namespace { int helper(int *p) { return *p; } }
static int sh(int *p) { return *p; }
int useAll(int *p) { return helper(p) + sh(p); }
int lambdas(int *p) { return [&] { return *p; }(); }
static int staticLambdas(int *p) { return [&] { return *p; }(); }
int useStatic(int *p) { return staticLambdas(p); }
inline namespace v1 { int versioned(int *p) { return *p; } }
struct V { int operator[](int *p) { return *p; } };
int useV(V &v, int *p) { return v[p] + versioned(p); }
}
extern "C" int cfun(int *p) { return *p; }
)cpp");
  std::map<std::string, std::string> Names;
  for (const auto &[Id, S] :
       getData(Summary)[UnsafetyScoreEntitySummary::summaryName()]) {
    const auto &U = static_cast<const UnsafetyScoreEntitySummary &>(*S);
    if (U.TranslationUnit || U.FilePath)
      continue;
    std::string &Info = Names[readableNameOf(Id)];
    Info = U.Internal ? "internal" : "external";
  }
  EXPECT_EQ(Names,
            (std::map<std::string, std::string>{
                {"WebCore::Box::get", "external"},
                {"WebCore::V::operator[]", "external"},
                {"WebCore::lambdas", "external"},
                {"WebCore::lambdas::(lambda)::operator()", "external"},
                {"WebCore::staticLambdas", "internal"},
                {"WebCore::staticLambdas::(lambda)::operator()", "internal"},
                {"WebCore::useAll", "external"},
                {"WebCore::useStatic", "external"},
                {"WebCore::useV", "external"},
                // A USR does not say which namespaces are inline.
                {"WebCore::v1::versioned", "external"},
                {"WebCore::viaBox", "external"},
                {"WebCore::withNested", "external"},
                {"WebCore::(anonymous namespace)::helper", "internal"},
                {"WebCore::sh", "internal"},
                {"cfun", "external"}}));
}

TEST_F(UnsafetyScoreExtractorTest, CalledWhereNoCallShowsIt) {
  // `main` is called by the startup of the program; an overrider of a method
  // of a system header may be called by system code. Their callers are not
  // all known.
  AST = tooling::buildASTFromCodeWithArgs(
      R"cpp(
#include <buf.h>
struct Mine : sys::Buf { long put(const char *s) override { return *s; } };
struct Other { virtual long put(const char *s) { return *s; } };
int main(int argc, char **argv) { return **argv; }
)cpp",
      {"-std=c++20", "-isystem/sys"}, "input.cc", "clang-tool",
      std::make_shared<PCHContainerOperations>(),
      tooling::getClangStripDependencyFileAdjuster(),
      {{"/sys/buf.h",
        "namespace sys { struct Buf { virtual long put(const char *s); }; }"}});
  ASSERT_TRUE(AST);
  auto Extractor =
      makeTUSummaryExtractor(UnsafetyScoreEntitySummary::Name.str(), Builder);
  Extractor->HandleTranslationUnit(AST->getASTContext());
  EXPECT_THAT(addressTakenOf("main"), UnorderedElementsAre("main"));
  const auto *Mine = cast<CXXRecordDecl>(declNamed("Mine"));
  const auto *Other = cast<CXXRecordDecl>(declNamed("Other"));
  auto AddressTaken = [&](const CXXRecordDecl *RD) {
    std::vector<std::string> Result;
    for (const CXXMethodDecl *MD : RD->methods())
      if (const UnsafetyScoreEntitySummary *S =
              MD->getNameAsString() == "put" ? summaryOf(MD) : nullptr)
        for (EntityId Id : S->AddressTaken)
          Result.push_back(nameOf(Id));
    return Result;
  };
  EXPECT_THAT(AddressTaken(Mine), UnorderedElementsAre("Mine::put"));
  EXPECT_THAT(AddressTaken(Other), testing::IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, MacroArgumentsAttributedToTheirSpelling) {
  extract(R"cpp(
#define ID(x) (x)
unsigned macroArg(unsigned *p) {
  return ID(
      *p);
}
)cpp");
  EXPECT_THAT(obligationsOf("macroArg"),
              UnorderedElementsAre("null@5:7", "lifetime@5:7=exported:0"));
}

TEST_F(UnsafetyScoreExtractorTest, FunctionPointerDereference) {
  extract(R"cpp(
void call(void (*fp)()) {
  (*fp)();
}
)cpp");
  EXPECT_THAT(obligationsOf("call"), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, LambdaBodyBelongsToCallOperator) {
  extract(R"cpp(
unsigned outer(unsigned *p) {
  auto l = [v = *p](unsigned *q) { return v + *q; };
  return l(p);
}
)cpp");
  // The init-capture is evaluated in `outer`; the body in `operator()`.
  EXPECT_THAT(obligationsOf("outer"),
              UnorderedElementsAre("null@3:17", "lifetime@3:17=exported:0"));
  EXPECT_THAT(obligationsOf("operator()"),
              UnorderedElementsAre("null@3:47", "lifetime@3:47=exported:0"));
}

TEST_F(UnsafetyScoreExtractorTest, TemplateInstantiations) {
  extract(R"cpp(
template <typename T> T get(T *p) { return *p; }
int use(int *p) { return get(p); }
)cpp");
  // The primary template is skipped; the instantiation is summarized.
  EXPECT_THAT(obligationsOf("get"),
              UnorderedElementsAre("null@2:44", "lifetime@2:44=exported:0"));
}

TEST_F(UnsafetyScoreExtractorTest, GlobalInitializer) {
  extract(R"cpp(
extern int *gp;
int g = *gp;
)cpp");
  EXPECT_THAT(obligationsOf("g"),
              UnorderedElementsAre("null@3:9", "lifetime@3:9"));
}

TEST_F(UnsafetyScoreExtractorTest, DefaultMemberInitializerBelongsToRecord) {
  extract(R"cpp(
extern int *gp;
struct WithInit {
  int x = *gp;
  int get() { return x; }
};
)cpp");
  EXPECT_THAT(obligationsOf("WithInit"),
              UnorderedElementsAre("null@4:11", "lifetime@4:11"));
  EXPECT_THAT(obligationsOf("get"), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, CompileTimeEvaluation) {
  extract(R"cpp(
consteval int ce(int a, int b) { return a / b; }
constexpr int kc = 4 / 2;
constinit int ki = 1 << 2;
int runtime(int *p) {
  constexpr int lc = 3 * 7;
  int arr[2 * 3] = {};
  if consteval {
    return *p;
  } else {
    return arr[lc % 6] + ce(1, 1);
  }
}
template <typename T> int spec(T t) noexcept(int(sizeof(T)) * 2 > 0) {
  return 0;
}
int useSpec() { return spec(1); }
int constantP(int *p) { return __builtin_constant_p(*p); }
)cpp");
  EXPECT_THAT(obligationsOf("ce"), IsEmpty());
  EXPECT_THAT(obligationsOf("kc"), IsEmpty());
  EXPECT_THAT(obligationsOf("ki"), IsEmpty());
  // Only the run-time branch remains, where `lc % 6` divides by a constant
  // and indexes within the array.
  EXPECT_THAT(
      obligationsOf("runtime"),
      UnorderedElementsAre("bounds@11:22=constant-index", "overflow@11:24"));
  EXPECT_THAT(obligationsOf("spec"), IsEmpty());
  EXPECT_THAT(obligationsOf("constantP"), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, StaticDataMembersAreTheirOwnContributors) {
  extract(R"cpp(
extern int *gp;
struct WithStatics {
  static inline int si = *gp;
  template <class T> static inline T vt = T(*gp);
};
int use() { return WithStatics::vt<int>; }
)cpp");
  EXPECT_THAT(obligationsOf("WithStatics"), IsEmpty());
  EXPECT_THAT(obligationsOf("si"),
              UnorderedElementsAre("null@4:26", "lifetime@4:26"));
}

TEST_F(UnsafetyScoreExtractorTest, ArrayCopiesStayInBounds) {
  extract(R"cpp(
int copies() {
  int arr[3] = {};
  auto [x, y, z] = arr;
  auto l = [arr] { return arr[0]; };
  return x + l();
}
)cpp");
  // Only `x + l()` remains; the implicit copy loops are in bounds.
  EXPECT_THAT(obligationsOf("copies"), ElementsAre("overflow@6:12"));
}

TEST_F(UnsafetyScoreExtractorTest, MemberPointers) {
  extract(R"cpp(
struct S { int m; int get(); };
int mp(S *p, S &r, int S::*field, int (S::*method)()) {
  return p->*field + (r.*method)();
}
)cpp");
  EXPECT_THAT(obligationsOf("mp"),
              UnorderedElementsAre("null@4:11", "lifetime@4:11=exported:0",
                                   "null@4:11#1", "null@4:24",
                                   "overflow@4:20"));
  // The object of the call through a member pointer may escape.
  EXPECT_THAT(unresolvedOf("mp"), ElementsAre("indirect:this=reference"));
}

TEST_F(UnsafetyScoreExtractorTest, OverloadedArrowAndStaticMembers) {
  extract(R"cpp(
struct T { int m; static int s; };
struct Ptr { T *Raw; T *operator->(); };
int arrow(Ptr p, T *t) {
  return p->m + t->s;
}
)cpp");
  // The overloaded `->` only returns a pointer, which `p->m` dereferences;
  // naming a static member through a pointer does not access the object.
  // (A Ptr holding no pointer would export nothing: what its `->` returns
  // would be the function's.)
  EXPECT_THAT(obligationsOf("arrow"),
              UnorderedElementsAre("overflow@5:15", "null@5:11",
                                   "lifetime@5:11=opaque:0"));
}

TEST_F(UnsafetyScoreExtractorTest, GenericLambda) {
  extract(R"cpp(
int generic(int *p) {
  auto g = [](auto *q) { return *q; };
  return g(p);
}
)cpp");
  EXPECT_THAT(obligationsOf("operator()"),
              UnorderedElementsAre("null@3:33", "lifetime@3:33=exported:0"));
}

TEST_F(UnsafetyScoreExtractorTest, LambdaInGenericLambda) {
  extract(R"cpp(
int nested(int *p) {
  return [](auto *x) { return [&] { return *x; }(); }(p);
}
)cpp");
  // The lambda in the specialization of the generic lambda is a contributor.
  using namespace ast_matchers;
  std::vector<std::string> All;
  for (const auto &M : match(cxxMethodDecl(hasName("operator()")).bind("m"),
                             AST->getASTContext()))
    for (std::string &O : obligationsOf(M.getNodeAs<CXXMethodDecl>("m")))
      All.push_back(std::move(O));
  EXPECT_THAT(All, testing::Contains("null@3:44"));
}

TEST_F(UnsafetyScoreExtractorTest, FileIncludedTwice) {
  AST = tooling::buildASTFromCodeWithArgs(
      R"cpp(
int twice(int r) {
#define OP r = r + 1;
#include "ops.def"
#undef OP
#define OP r = r * 2;
#include "ops.def"
  return r;
}
)cpp",
      {"-std=c++20"}, "input.cc", "clang-tool",
      std::make_shared<PCHContainerOperations>(),
      tooling::getClangStripDependencyFileAdjuster(), {{"ops.def", "OP\n"}});
  ASSERT_TRUE(AST);
  auto Extractor =
      makeTUSummaryExtractor(UnsafetyScoreEntitySummary::Name.str(), Builder);
  Extractor->HandleTranslationUnit(AST->getASTContext());
  // Both inclusions refer to one file, so the obligations they produce at the
  // same location are told apart by the macro they come from.
  EXPECT_THAT(obligationsOf("twice"),
              UnorderedElementsAre("overflow@1:1", "overflow@1:1"));
  EXPECT_EQ(expansionsOf("twice"), 2u);
}

TEST_F(UnsafetyScoreExtractorTest, DefaultArgumentsBelongToTheCallee) {
  extract(R"cpp(
extern int *gp;
int defaulted(int x = *gp) noexcept(sizeof(int) * 2 > 0) { return x; }
int caller() { return defaulted(); }
)cpp");
  EXPECT_THAT(obligationsOf("defaulted"),
              UnorderedElementsAre("null@3:23", "lifetime@3:23"));
  EXPECT_THAT(obligationsOf("caller"), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, NullChecks) {
  extract(R"cpp(
void abort() __attribute__((noreturn));
struct S { int m; };
int checks(S *a, S *b, S *c, S *d, S *e) {
  int r = 0;
  if (a)
    r += a->m;
  if (b != nullptr && b->m)
    r += 1;
  if (!c)
    abort();
  r += c->m;
  if (d == 0)
    return r;
  r += e ? e->m : d->m;
  return r;
}
)cpp");
  EXPECT_THAT(obligationsOf("checks"),
              UnorderedElementsAre(
                  "overflow@7:7", "null@7:11=known-non-null",
                  "lifetime@7:11=exported:0", "null@8:24=known-non-null",
                  "lifetime@8:24=exported:1", "overflow@9:7", "overflow@12:5",
                  "null@12:9=known-non-null", "lifetime@12:9=exported:2",
                  "overflow@15:5", "null@15:13=known-non-null",
                  "lifetime@15:13=exported:4", "null@15:20=known-non-null",
                  "lifetime@15:20=exported:3"));
}

TEST_F(UnsafetyScoreExtractorTest, NonNullValues) {
  extract(R"cpp(
namespace std { struct nothrow_t {}; extern const nothrow_t nothrow; }
void *operator new(unsigned long, const std::nothrow_t &) noexcept;
struct S { int m; };
unsigned values(S *p, S *q, unsigned u) {
  S local;
  p = &local;
  u = u + p->m;
  S *n = new S;
  u = u + n->m;
  S *t = new (std::nothrow) S;
  u = u + t->m;
  p = q;
  return u + p->m;
}
)cpp");
  // `new (std::nothrow)` may return null, and `p = q` forgets what was known.
  EXPECT_THAT(obligationsOf("values"),
              UnorderedElementsAre(
                  "null@8:12=known-non-null", "lifetime@8:12",
                  "null@10:12=known-non-null", "lifetime@10:12", "null@12:12",
                  "lifetime@12:12", "null@14:15", "lifetime@14:15"));
}

TEST_F(UnsafetyScoreExtractorTest, NullChecksOnlyTrackUnaliasedLocals) {
  extract(R"cpp(
struct S { int m; };
void reset(S **pp);
unsigned aliased(S *p, S *q, S *r) {
  unsigned u = 0;
  if (!p || !q || !r)
    return u;
  reset(&p);
  u = u + p->m;
  auto l = [&q] { q = nullptr; };
  l();
  u = u + q->m;
  S *&ref = r;
  return u + r->m + ref->m;
}
)cpp");
  // Each pointer may have changed through an alias since it was checked.
  EXPECT_THAT(obligationsOf("aliased"),
              UnorderedElementsAre("null@9:12", "lifetime@9:12", "null@12:12",
                                   "lifetime@12:12=opaque:1", "null@14:15",
                                   "lifetime@14:15=opaque:2", "null@14:24",
                                   "lifetime@14:24=opaque:2"));
}

TEST_F(UnsafetyScoreExtractorTest, NullChecksInLoops) {
  extract(R"cpp(
struct Node { Node *next; unsigned v; };
unsigned loops(Node *n) {
  unsigned sum = 0;
  while (n) {
    sum = sum + n->v;
    n = n->next;
  }
  for (Node *i = n; i; i = i->next)
    sum = sum + i->v;
  return sum;
}
)cpp");
  EXPECT_THAT(obligationsOf("loops"),
              UnorderedElementsAre(
                  "null@6:18=known-non-null", "lifetime@6:18=opaque:0",
                  "null@7:10=known-non-null", "lifetime@7:10=opaque:0",
                  "null@9:29=known-non-null", "lifetime@9:29=opaque:0",
                  "null@10:18=known-non-null", "lifetime@10:18=opaque:0"));
}

TEST_F(UnsafetyScoreExtractorTest, ConstantIndexWithinArray) {
  extract(R"cpp(
int index(unsigned i, int (*pa)[3]) {
  int arr[4] = {};
  int m[2][3] = {};
  int *last = arr + 3;
  int *end = arr + 4;
  int *back = (arr + 3) - 2;
  return arr[0] + arr[4] + arr[-1] + arr[i] + 3[arr] + m[1][2] + m[0][3] +
         (*pa)[2] + "abc"[3] + arr[4294967296LL];
}
)cpp");
  // The pointer one past the end is not accepted, since dereferencing it
  // would not be charged a Bounds obligation.
  std::vector<std::string> Bounds;
  for (std::string &O : obligationsOf("index"))
    if (StringRef(O).starts_with("bounds"))
      Bounds.push_back(O);
  EXPECT_THAT(Bounds,
              UnorderedElementsAre(
                  "bounds@5:19=constant-index", "bounds@6:18",
                  "bounds@7:20=constant-index", "bounds@7:25",
                  "bounds@8:15=constant-index", "bounds@8:24", "bounds@8:34",
                  "bounds@8:43", "bounds@8:52=constant-index",
                  "bounds@8:59=constant-index", "bounds@8:62=constant-index",
                  "bounds@8:69=constant-index", "bounds@8:72",
                  "bounds@9:17=constant-index", "bounds@9:28=constant-index",
                  "bounds@9:48"));
}

TEST_F(UnsafetyScoreExtractorTest, NullCheckDischargeSites) {
  extract(R"cpp(
struct B { int b; };
struct S : B { int m; };
S *make();
int sites(S *p, int *a, int S::*mp) {
  int r = 0;
  if (__builtin_expect(p != nullptr, 1)) {
    B *base = p;
    r = base->b + (p->*mp);
  }
  if (a)
    r = a[r];
  if (S *q = make())
    r = q->m;
  return r;
}
)cpp");
  EXPECT_THAT(obligationsOf("sites"),
              UnorderedElementsAre(
                  "null@9:13=known-non-null", "lifetime@9:13=exported:0",
                  "overflow@9:17", "null@9:21=known-non-null",
                  "lifetime@9:21=exported:0", "null@9:21#1",
                  "bounds@12:12=exported:1", "null@12:12=known-non-null",
                  "lifetime@12:12=exported:1", "null@14:10=known-non-null",
                  "lifetime@14:10"));
}

TEST_F(UnsafetyScoreExtractorTest, NullCheckSoundness) {
  extract(R"cpp(
void abort() __attribute__((noreturn));
struct S { int m; static int s; static void sf(); };
void use(int *, int);
int x;
extern int weak __attribute__((weak));
void *operator new(unsigned long, void *p) noexcept;
void soundness(int *p, int *q, S *s, int *volatile v, void *buf) {
  static int *st;
  if (!st) abort();
  use(nullptr, 0);
  *st = 1;
  switch (p != nullptr) {
  case false:
    *p = 1;
    break;
  default:
    break;
  }
  s->sf();
  s->s = 1;
  s->m = 1;
  (void)__builtin_constant_p(*q);
  *q = 1;
  if (v)
    *v = 1;
  int *w = &weak;
  *w = 1;
  int *n = new (buf) int;
  *n = 1;
}
)cpp");
  // None of these pointers is known to be non-null where it is dereferenced.
  // (An assignment within an expression is followed in the order the CFG
  // evaluates it, `use(r = &x, *r)` included: an estimate.)
  for (const std::string &O : obligationsOf("soundness"))
    EXPECT_THAT(O, testing::Not(testing::HasSubstr("known-non-null")));
}

/// \returns the Null obligations among \p Obligations.
static std::vector<std::string>
nullObligations(std::vector<std::string> Obligations) {
  llvm::erase_if(Obligations, [](const std::string &O) {
    return !StringRef(O).starts_with("null");
  });
  return Obligations;
}

TEST_F(UnsafetyScoreExtractorTest, NullChecksOfFieldsAndGlobals) {
  extract(R"cpp(
struct Node { int v; Node *next; void f(); };
Node *g;
struct Holder {
  Node *m;
  int member() { return m ? m->v : 0; }
  int viaThis() { return this->m ? this->m->v : 0; }
  int paren() { return (*this).m ? m->v : 0; }
  int call() { if (!m) return 0; m->f(); return m->v; }
};
int fields(Node *pp, Node &pr, Node s) {
  int r = 0;
  if (pp->next) r += pp->next->v;
  if (pr.next) r += pr.next->v;
  if (s.next) r += s.next->v;
  if (g) r += g->v;
  if (pp->next->next) r += pp->next->next->v;
  return r;
}
)cpp");
  EXPECT_THAT(nullObligations(obligationsOf("Holder::member")),
              ElementsAre("null@6:30=known-non-null"));
  EXPECT_THAT(nullObligations(obligationsOf("Holder::viaThis")),
              ElementsAre("null@7:43=known-non-null"));
  EXPECT_THAT(nullObligations(obligationsOf("Holder::paren")),
              ElementsAre("null@8:37=known-non-null"));
  // The member function `m->f()` calls may change `m`.
  EXPECT_THAT(nullObligations(obligationsOf("Holder::call")),
              ElementsAre("null@9:35=known-non-null", "null@9:50"));
  // Through a pointer or reference parameter, of a parameter passed by
  // value, a global; not a field of a field.
  EXPECT_THAT(nullObligations(obligationsOf("fields")),
              UnorderedElementsAre(
                  "null@13:9", "null@13:24=known-non-null",
                  "null@13:30=known-non-null", "null@14:28=known-non-null",
                  "null@15:26=known-non-null", "null@16:16=known-non-null",
                  "null@17:9=known-non-null", "null@17:15",
                  "null@17:30=known-non-null", "null@17:36=known-non-null",
                  "null@17:42"));
}

TEST_F(UnsafetyScoreExtractorTest, NullChecksOfFieldsAreForgottenWhenWritten) {
  extract(R"cpp(
struct Node { int v; Node *next; };
struct Other { Node *link; };
void touch();
int pure(int) __attribute__((const));
Node *g;
int written(Node *pp, Node *q, Other *o, Node **alias, int *ip) {
  int r = 0;
  if (pp->next) { touch(); r += pp->next->v; }
  if (pp->next) { q->next = q; r += pp->next->v; }
  if (pp->next) { o->link = q; r += pp->next->v; }
  if (pp->next) { *alias = q; r += pp->next->v; }
  if (pp->next) { *ip = 1; q->v = 2; r += pure(r) + pp->next->v; }
  if (g) { touch(); r += g->v; }
  if (g) { *alias = q; r += g->v; }
  if (g) { q->next = q; r += g->v; }
  if (pp->next) { pp = q; r += pp->next->v; }
  return r;
}
int escaped(Node *pp) {
  Node **e = &pp->next;
  if (!pp->next)
    return 0;
  *e = nullptr;
  return pp->next->v;
}
)cpp");
  // A call (even of a `const` function), any store to a field or through a
  // pointer, and reassigning the base forget the check of `pp->next`. A
  // store to a field does not change a local variable.
  std::vector<std::string> Credited;
  for (const std::string &O : nullObligations(obligationsOf("written")))
    if (StringRef(O).ends_with("=known-non-null"))
      Credited.push_back(O);
  EXPECT_THAT(Credited,
              UnorderedElementsAre(
                  // The bases `pp->`, known since the first condition.
                  "null@9:35=known-non-null", "null@10:9=known-non-null",
                  "null@10:39=known-non-null", "null@11:9=known-non-null",
                  "null@11:39=known-non-null", "null@12:9=known-non-null",
                  "null@12:38=known-non-null", "null@13:9=known-non-null",
                  "null@13:55=known-non-null", "null@17:9=known-non-null"));
  // Its address was taken before the check, and a store through it changed
  // it.
  EXPECT_THAT(nullObligations(obligationsOf("escaped")),
              UnorderedElementsAre("null@21:17", "null@22:10=known-non-null",
                                   "null@24:3=known-non-null",
                                   "null@25:12=known-non-null", "null@25:18"));
}

TEST_F(UnsafetyScoreExtractorTest, NullChecksOfFieldsSoundness) {
  extract(R"cpp(
struct Node { int v; Node *next; };
struct Guard { ~Guard(); };
union U { Node *p; long i; };
struct V { Node *volatile p; };
void touch();
Node *volatile vg;
int soundness(Node *pp, U *u, Node *&ref, Node *q, V *vp) {
  int r = 0;
  if (pp->next) { { Guard g; } r += pp->next->v; }
  if (u->p) { u->i = 0; r += u->p->v; }
  if (ref) { q->next = q; r += ref->v; }
  if (vg) r += vg->v;
  if (vp->p) r += vp->p->v;
  if (pp->next) r += (touch(), pp->next->v);
  if (pp->next) { asm(""); r += pp->next->v; }
  if (pp->next) { Guard{}; r += pp->next->v; }
  return r;
}
int lambda(Node *pp) {
  if (pp->next) { [&] { pp->next = nullptr; }(); return pp->next->v; }
  return 0;
}
)cpp");
  // A destructor, a union member, a store to a pointer a reference may
  // designate, volatile pointers, a call within an expression, inline
  // assembly, a temporary's destructor, a lambda call: only the bases (`pp->`,
  // `u->`, `vp->`), parameters nothing changes, are known to be non-null.
  std::vector<std::string> Credited;
  for (const std::string &O : nullObligations(obligationsOf("soundness")))
    if (StringRef(O).ends_with("=known-non-null"))
      Credited.push_back(O);
  EXPECT_THAT(Credited,
              UnorderedElementsAre(
                  "null@10:39=known-non-null", "null@11:16=known-non-null",
                  "null@11:31=known-non-null", "null@14:21=known-non-null",
                  "null@15:9=known-non-null", "null@15:34=known-non-null",
                  "null@16:9=known-non-null", "null@16:35=known-non-null",
                  "null@17:9=known-non-null", "null@17:35=known-non-null"));
  // The lambda only reads `pp` itself, which stays known to be non-null; it
  // may store to `pp->next`.
  Credited.clear();
  for (const std::string &O : nullObligations(obligationsOf("lambda")))
    if (StringRef(O).ends_with("=known-non-null"))
      Credited.push_back(O);
  EXPECT_THAT(Credited, UnorderedElementsAre("null@21:59=known-non-null"));
}

TEST_F(UnsafetyScoreExtractorTest, NullChecksAcrossInitializersAndConditions) {
  extract(R"cpp(
struct T { int x, y; T *n; int f(); };
struct Tmp { ~Tmp(); int st(); };
struct S { int id(); Tmp ws(); void q(); S *m; };
struct A {
  int b, c;
  A(T *p) : b(p->x), c(p->y) {}
};
void cond(S *g, S *o) {
  if (o->m && g->id() == 1 && g->ws().st() == 1)
    g->q();
}
int reads(T *p) {
  int r = p->x;
  auto l = [&] { return r + p->y; };
  return l() + p->f();
}
int writes(T *p) {
  int r = p->x;
  auto l = [&] { p = p->n; return r; };
  return l() + p->f();
}
)cpp");
  // The member initializers run before the body, in order: `p` is
  // dereferenced by the first.
  EXPECT_THAT(nullObligations(obligationsOf("A::A")),
              UnorderedElementsAre("null@7:16", "null@7:25=known-non-null"));
  // What the operands of a condition with temporaries to destroy show
  // reaches the branch, for a parameter (not for what is in memory).
  EXPECT_THAT(nullObligations(obligationsOf("cond")),
              UnorderedElementsAre("null@10:8", "null@10:16",
                                   "null@10:32=known-non-null",
                                   "null@11:6=known-non-null"));
  // A lambda that only reads a variable it captures by reference does not
  // change it; one that assigns it may, whenever it is called.
  EXPECT_THAT(nullObligations(obligationsOf("reads")),
              UnorderedElementsAre("null@14:12", "null@16:17=known-non-null"));
  EXPECT_THAT(nullObligations(obligationsOf("writes")),
              UnorderedElementsAre("null@19:12", "null@21:17"));
}

TEST_F(UnsafetyScoreExtractorTest, NullChecksAndTemporaries) {
  extract(R"cpp(
struct Tmp { ~Tmp(); int st(); };
Tmp mk();
struct H { int *f; };
int stmt(H *h) {
  int a = mk().st() + *h->f;
  return a + *h->f;
}
int plain(H *h) {
  int a = *h->f;
  return a + *h->f;
}
int cond(H *h) {
  if (__builtin_expect(h->f != nullptr, mk().st()))
    return *h->f;
  return 0;
}
int orFalse(int *p, int *q) {
  if (!(!p || *q == 0))
    return *p + *q;
  return 0;
}
)cpp");
  // The destructor of a temporary runs at the end of its full expression,
  // and may change what is in memory: `h->f` after it is not known, nor
  // after a condition with one, unlike after a full expression without.
  EXPECT_THAT(nullObligations(obligationsOf("stmt")), Contains("null@7:14"));
  EXPECT_THAT(nullObligations(obligationsOf("plain")),
              Contains("null@11:14=known-non-null"));
  EXPECT_THAT(nullObligations(obligationsOf("cond")), Contains("null@15:12"));
  // Where `a || b` is false, both operands were evaluated: what each tests
  // and dereferences holds.
  EXPECT_THAT(nullObligations(obligationsOf("orFalse")),
              UnorderedElementsAre("null@19:15", "null@20:12=known-non-null",
                                   "null@20:17=known-non-null"));
}

TEST_F(UnsafetyScoreExtractorTest, NullChecksForgetStoresToFields) {
  extract(R"cpp(
struct S { int *p; };
struct R { int *&r; };
struct I { int &i; };
int *g;
int e1(S &s, R &o) { if (s.p) { o.r = nullptr; return *s.p; } return 0; }
int e2(R &o) { if (g) { o.r = nullptr; return *g; } return 0; }
int e3(S *s, R *o) { if (s->p) { o->r = nullptr; return *s->p; } return 0; }
int ints(S &s, I &o) { if (s.p) { o.i = 0; return *s.p; } return 0; }
)cpp");
  // Any store to a field forgets what is known of memory, whatever its
  // type.
  EXPECT_THAT(nullObligations(obligationsOf("e1")), ElementsAre("null@6:55"));
  EXPECT_THAT(nullObligations(obligationsOf("e2")), ElementsAre("null@7:47"));
  EXPECT_THAT(nullObligations(obligationsOf("e3")),
              UnorderedElementsAre("null@8:27", "null@8:35", "null@8:57",
                                   "null@8:59=known-non-null"));
  EXPECT_THAT(nullObligations(obligationsOf("ints")), ElementsAre("null@9:51"));
}

TEST_F(UnsafetyScoreExtractorTest, NullChecksForgetStoresAndBuiltinEffects) {
  AST = tooling::buildASTFromCodeWithArgs(
      R"c(
struct S { int *p; };
int *g;
_Atomic int flag, ack;
volatile int vflag;
int f1(void) { if (g) { flag = 1; while (!ack) {} return *g; } return 0; }
int f2(struct S *s) { if (s->p) { flag = 1; while (!ack) {} return *s->p; } return 0; }
int f4(void) { if (g) { ++flag; return *g; } return 0; }
int load(void) { if (g) { while (!ack) {} return *g; } return 0; }
int v1(void) { if (g) { vflag = 1; return *g; } return 0; }
int v2(void) { if (g) { while (!vflag) {} return *g; } return 0; }
int dmb(void) { if (g) { __builtin_arm_dmb(11); return *g; } return 0; }
int fetch(void) { if (g) { __builtin_prefetch(g); return *g; } return 0; }
int plain(int *ip) { if (g) { return __builtin_expect(*ip, 1) + *g; } return 0; }
)c",
      {"-std=c11", "--target=aarch64-apple-macos"}, "input.c");
  ASSERT_TRUE(AST);
  auto Extractor =
      makeTUSummaryExtractor(UnsafetyScoreEntitySummary::Name.str(), Builder);
  Extractor->HandleTranslationUnit(AST->getASTContext());
  // A store to a global (atomic or volatile, or not) forgets memory; so do a
  // barrier and a builtin called for its effect, but not a builtin computing
  // a value. Loads are not stores: `load` and `v2` keep what they know. Only
  // the base `s->` of f2 is known.
  for (StringRef F : {"f1", "f4", "v1", "dmb", "fetch"})
    for (const std::string &O : nullObligations(obligationsOf(F)))
      EXPECT_THAT(O, testing::Not(testing::HasSubstr("known-non-null"))) << F;
  EXPECT_THAT(nullObligations(obligationsOf("f2")),
              UnorderedElementsAre("null@7:28", "null@7:68",
                                   "null@7:70=known-non-null"));
  for (StringRef F : {"load", "v2"})
    EXPECT_THAT(nullObligations(obligationsOf(F)),
                ElementsAre(testing::EndsWith("=known-non-null")))
        << F;
  EXPECT_THAT(nullObligations(obligationsOf("plain")),
              UnorderedElementsAre("null@14:55", "null@14:65=known-non-null"));
}

constexpr StringRef SmartPointers = R"cpp(
namespace std {
template <class T> struct unique_ptr {
  T *p;
  T &operator*() const;
  T *operator->() const;
  T *get() const;
  explicit operator bool() const;
  void reset();
  unique_ptr &operator=(unique_ptr &&);
};
template <class T> bool operator==(const unique_ptr<T> &, decltype(nullptr));
template <class T> struct shared_ptr {
  T *p;
  T &operator*() const;
  T *operator->() const;
  explicit operator bool() const;
};
template <class T> T &&move(T &t) { return static_cast<T &&>(t); }
} // namespace std
)cpp";

TEST_F(UnsafetyScoreExtractorTest, NullChecksOfSmartPointers) {
  extract((SmartPointers + R"cpp(
struct S { int v; void f(); };
std::unique_ptr<S> gu;
struct H {
  std::unique_ptr<S> m;
  int member() { return m ? m->v : 0; }
};
int smart(std::unique_ptr<S> &r, std::shared_ptr<S> sp) {
  std::unique_ptr<S> l;
  int x = 0;
  if (l) x += l->v;
  if (!r) return 0;
  x += (*r).v;
  if (r.get()) x += r->v;
  if (gu != nullptr) x += gu->v;
  if (sp) { sp->f(); x += sp->v; }
  if (l.get() != nullptr) { l->f(); x += l->v; }
  return x;
}
)cpp")
              .str());
  EXPECT_THAT(nullObligations(obligationsOf("H::member")),
              ElementsAre("null@26:30=known-non-null"));
  // `sp`, a parameter, and `l`, a local, nothing else may change: a call does
  // not forget them.
  EXPECT_THAT(nullObligations(obligationsOf("smart")),
              UnorderedElementsAre(
                  "null@31:16=known-non-null", "null@33:9=known-non-null",
                  "null@34:22=known-non-null", "null@35:29=known-non-null",
                  "null@36:15=known-non-null", "null@36:29=known-non-null",
                  "null@37:30=known-non-null", "null@37:43=known-non-null"));
}

TEST_F(UnsafetyScoreExtractorTest, NullChecksOfFancyPointersAreNotFollowed) {
  extract(R"cpp(
namespace std {
template <class T> struct default_delete { using pointer = T *; };
template <class T, class D = default_delete<T>> struct unique_ptr {
  using pointer = typename D::pointer;
  pointer p;
  T &operator*() const;
  explicit operator bool() const;
};
} // namespace std
struct Handle { int *raw; explicit operator bool() const; };
struct HandleDelete { using pointer = Handle; };
int fancy(std::unique_ptr<int> a, std::unique_ptr<int, HandleDelete> b) {
  return (a ? *a : 0) + (b ? *b : 0);
}
)cpp");
  // The operations of a pointer the deleter names may run any code.
  EXPECT_THAT(nullObligations(obligationsOf("fancy")),
              UnorderedElementsAre("null@14:15=known-non-null", "null@14:30"));
}

TEST_F(UnsafetyScoreExtractorTest, NullChecksOfSmartPointersAreForgotten) {
  extract((SmartPointers + R"cpp(
struct S { int v; };
void touch();
void take(std::unique_ptr<S> &);
std::unique_ptr<S> gu;
int forgotten(std::unique_ptr<S> &r, std::unique_ptr<S> &other) {
  std::unique_ptr<S> l, m, n;
  int x = 0;
  if (l) { l.reset(); x += l->v; }
  if (m) { m = std::move(other); x += m->v; }
  if (n) { take(n); x += n->v; }
  if (r) { touch(); x += r->v; }
  if (gu) { other.reset(); x += gu->v; }
  return x;
}
)cpp")
              .str());
  for (const std::string &O : nullObligations(obligationsOf("forgotten")))
    EXPECT_THAT(O, testing::Not(testing::HasSubstr("known-non-null")));
}

TEST_F(UnsafetyScoreExtractorTest, NullChecksOfOwnedFieldsWin) {
  extract(R"cpp(
struct [[gsl::Owner]] Box {
  int *p;
  int checked() { return p ? *p : 0; }
  int unchecked() { return *p; }
};
)cpp");
  // The check discharges the Null obligation; the class still vouches for
  // the lifetime.
  EXPECT_THAT(obligationsOf("Box::checked"),
              UnorderedElementsAre("null@4:30=known-non-null",
                                   "lifetime@4:30=owner-invariant"));
  EXPECT_THAT(obligationsOf("Box::unchecked"),
              UnorderedElementsAre("null@5:28=owner-invariant",
                                   "lifetime@5:28=owner-invariant"));
  // Only what the class discharges trusts it.
  const UnsafetyScoreEntitySummary *Checked =
      summaryOf(declNamed("Box::checked"));
  ASSERT_TRUE(Checked);
  for (const Obligation &O : Checked->Obligations)
    EXPECT_EQ(O.Trusts.has_value(), O.By == Mechanism::OwnerInvariant);
}

TEST_F(UnsafetyScoreExtractorTest, SanitizersThatCannotRecoverTrap) {
  compiled();
  extract(R"cpp(
struct B { virtual ~B(); int m; };
struct D : B {};
int checked(int *p, int i, int j, double d, B *b) {
  int arr[4] = {};
  int r = *p + i / j + (i << j) + arr[i] + int(d);
  r += p[i];
  (void)static_cast<D *>(b);
  return r + b->m;
}
__attribute__((no_sanitize("signed-integer-overflow"))) int unchecked(int i) {
  return i + 1;
}
)cpp",
          {"-std=c++20", "-fsanitize=signed-integer-overflow,integer-divide-"
                         "by-zero,shift,null,array-bounds,float-cast-overflow,"
                         "vptr"});
  // Lifetime, the bounds of `p[i]` and the downcast, which these sanitizers
  // do not check, remain unsafe; `p` is non-null at `p[i]` since `*p` would
  // have trapped.
  EXPECT_THAT(obligationsOf("checked"),
              UnorderedElementsAre(
                  "null@6:11=sanitizer", "lifetime@6:11=exported:0",
                  "overflow@6:14=sanitizer", "div-by-zero@6:18=sanitizer",
                  "overflow@6:18=sanitizer", "overflow@6:22=sanitizer",
                  "shift@6:27=sanitizer", "overflow@6:33=sanitizer",
                  "bounds@6:40=sanitizer", "overflow@6:42=sanitizer",
                  "conversion@6:48=sanitizer", "overflow@7:5=sanitizer",
                  "bounds@7:11=exported:0", "null@7:11=known-non-null",
                  "lifetime@7:11=exported:0", "cast@8:9=exported:4",
                  "overflow@9:12=sanitizer", "null@9:15=sanitizer",
                  "lifetime@9:15=exported:4"));
  EXPECT_THAT(obligationsOf("unchecked"), ElementsAre("overflow@12:12"));
}

TEST_F(UnsafetyScoreExtractorTest, SanitizersThatRecoverDoNotTrap) {
  CodeGenOpts.SanitizeRecover.set(SanitizerKind::SignedIntegerOverflow, true);
  compiled();
  extract("int add(int i) { return i + 1; }",
          {"-fsanitize=signed-integer-overflow"});
  EXPECT_THAT(obligationsOf("add"), ElementsAre("overflow@1:27"));
}

TEST_F(UnsafetyScoreExtractorTest, SanitizersWithoutCompilationDoNotTrap) {
  extract("int add(int i) { return i + 1; }",
          {"-fsanitize=signed-integer-overflow"});
  EXPECT_THAT(obligationsOf("add"), ElementsAre("overflow@1:27"));
}

TEST_F(UnsafetyScoreExtractorTest, Trapv) {
  compiled();
  extract("int ops(int i, int j) { return -i * j + i / j; }", {"-ftrapv"});
  // -ftrapv does not check division.
  EXPECT_THAT(obligationsOf("ops"),
              UnorderedElementsAre("overflow@1:32=trapv", "overflow@1:35=trapv",
                                   "overflow@1:39=trapv", "div-by-zero@1:43",
                                   "overflow@1:43"));
}

TEST_F(UnsafetyScoreExtractorTest, Wrapv) {
  extract("int ops(int i, int j) { return -i * j + i / j; }", {"-fwrapv"});
  // -fwrapv defines wrapping, but not INT_MIN / -1.
  EXPECT_THAT(obligationsOf("ops"),
              UnorderedElementsAre("div-by-zero@1:43", "overflow@1:43"));
}

TEST_F(UnsafetyScoreExtractorTest, SanitizerReplacesTrapv) {
  // A recovering sanitizer checks the overflow instead of -ftrapv.
  CodeGenOpts.SanitizeRecover.set(SanitizerKind::SignedIntegerOverflow, true);
  compiled();
  extract("int add(int i) { return i + 1; }",
          {"-ftrapv", "-fsanitize=signed-integer-overflow"});
  EXPECT_THAT(obligationsOf("add"), ElementsAre("overflow@1:27"));
}

TEST_F(UnsafetyScoreExtractorTest, TrapvHandlerMayReturn) {
  compiled();
  extract("int add(int i) { return i + 1; }",
          {"-ftrapv", "-ftrapv-handler=handler"});
  EXPECT_THAT(obligationsOf("add"), ElementsAre("overflow@1:27"));
}

// The C library functions the Safe Buffers model knows to be unsafe.
constexpr StringRef LibcDecls = R"cpp(
extern "C" {
void *memcpy(void *, const void *, unsigned long);
char *strcpy(char *, const char *);
int sprintf(char *, const char *, ...);
unsigned long strlen(const char *);
}
)cpp";

TEST_F(UnsafetyScoreExtractorTest, UnsafeLibcCalls) {
  extract((LibcDecls + R"cpp(
void libc(char *d, const char *s, unsigned long n) {
  memcpy(d, s, n);
  strcpy(d, s);
  sprintf(d, "%s", s);
  strlen("literal");
}
)cpp")
              .str());
  // `sprintf` is both a libc function and one with the format attribute; it
  // is charged once. A string literal is null-terminated. Clang declares the
  // buffer and the format of `sprintf` non-null: passing them is a Null
  // obligation (an array is never null).
  EXPECT_THAT(obligationsOf("libc"),
              UnorderedElementsAre("bounds@10:3", "bounds@11:3", "null@12:11",
                                   "null@12:14=known-non-null", "bounds@12:3"));
}

TEST_F(UnsafetyScoreExtractorTest, UnsafeBufferUsageAttribute) {
  extract(R"cpp(
[[clang::unsafe_buffer_usage]] void unsafeFn(int *);
struct UnsafeCtor {
  [[clang::unsafe_buffer_usage]] UnsafeCtor(int *, int);
};
struct WithField {
  [[clang::unsafe_buffer_usage]] int *ptr;
  int *safe;
};
int *attrs(int *p, WithField &w) {
  unsafeFn(p);
  UnsafeCtor u(p, 1);
  w.safe = w.ptr;
  return w.safe;
}
)cpp");
  // A call of an annotated function of the scored code is charged as that
  // of any (here, what any callee may do with what it is given), not one
  // Bounds obligation more. Accessing the annotated field has no undefined
  // behavior of its own. Storing in what a reference parameter designates
  // lets the pointer escape, up to the callers, which provide what it is
  // loaded from.
  EXPECT_THAT(obligationsOf("attrs"), ElementsAre("escape@13:10=opaque:1"));
}

TEST_F(UnsafetyScoreExtractorTest, SafeBuffersKeysMatchTheBuiltinOperation) {
  extract(R"cpp(
struct Buf { [[clang::unsafe_buffer_usage]] int &operator[](int); };
template <typename T> int &get(T &t, int i) { return t[i]; }
int use(int *p, Buf &b, int i) { return get(p, i) + get(b, i); }
)cpp");
  // The raw subscript is charged at the `]`: the extent of the buffer `t`
  // refers to is up to the caller. The annotated operator of the scored code
  // is charged as any call.
  using namespace ast_matchers;
  std::vector<std::vector<std::string>> Bounds;
  for (const auto &M :
       match(functionDecl(hasName("get"), isTemplateInstantiation()).bind("f"),
             AST->getASTContext())) {
    std::vector<std::string> B;
    for (const std::string &O : obligationsOf(M.getNodeAs<NamedDecl>("f")))
      if (StringRef(O).starts_with("bounds"))
        B.push_back(O);
    Bounds.push_back(B);
  }
  EXPECT_THAT(Bounds,
              ElementsAre(ElementsAre("bounds@3:57=exported:0"), IsEmpty()));
}

TEST_F(UnsafetyScoreExtractorTest, RawPointerOperationsChargedOnce) {
  extract(R"cpp(
int raw(int *p, int i) {
  p++;
  return p[i] + *(p + i);
}
)cpp");
  // The Safe Buffers model reports the same three operations.
  EXPECT_THAT(obligationsOf("raw"),
              UnorderedElementsAre(
                  "bounds@3:4=exported:0", "bounds@4:13", "null@4:13",
                  "lifetime@4:13=exported:0", "bounds@4:21", "null@4:17",
                  "lifetime@4:17=exported:0", "overflow@4:15"));
}

TEST_F(UnsafetyScoreExtractorTest, SafeBuffersInLambdas) {
  extract((LibcDecls + R"cpp(
void outer(char *d, const char *s) {
  auto l = [&] {
    memcpy(d, s, 1);
    auto nested = [&] { strcpy(d, s); };
    nested();
  };
  l();
  memcpy(d, s, 2);
}
)cpp")
              .str());
  // The analysis looks at lambdas with the enclosing function, but their
  // bodies are charged to their call operators.
  EXPECT_THAT(obligationsOf("outer"), ElementsAre("bounds@16:3"));
  using namespace ast_matchers;
  std::map<unsigned, std::vector<std::string>> ByLine;
  for (const auto &M : match(cxxMethodDecl(hasName("operator()")).bind("m"),
                             AST->getASTContext())) {
    const auto *MD = M.getNodeAs<CXXMethodDecl>("m");
    ByLine[AST->getSourceManager().getPresumedLineNumber(MD->getLocation())] =
        obligationsOf(MD);
  }
  EXPECT_THAT(
      ByLine,
      ElementsAre(std::pair{10u, std::vector<std::string>{"bounds@11:5"}},
                  std::pair{12u, std::vector<std::string>{"bounds@12:25"}}));
}

TEST_F(UnsafetyScoreExtractorTest, SafeBuffersInBlocksAndMemberInitializers) {
  extract((LibcDecls + R"cpp(
void withBlock(char *d, const char *s) {
  void (^b)(void) = ^{ memcpy(d, s, 1); };
  void (^c)(void) = ^{ [&] { strcpy(d, s); }(); };
}
struct WithInit {
  void *p = memcpy(nullptr, nullptr, 0);
};
)cpp")
              .str(),
          {"-std=c++20", "-fblocks"});
  // Blocks are analyzed on their own, but charged to the enclosing function.
  // A lambda in a block is analyzed and charged on its own.
  EXPECT_THAT(obligationsOf("withBlock"), ElementsAre("bounds@10:24"));
  EXPECT_THAT(obligationsOf("operator()"), ElementsAre("bounds@11:30"));
  EXPECT_THAT(obligationsOf("WithInit"), ElementsAre("bounds@14:13"));
}

TEST_F(UnsafetyScoreExtractorTest, NoLibcCallsInC) {
  AST = tooling::buildASTFromCodeWithArgs(R"c(
void *memcpy(void *, const void *, unsigned long);
void c(char *d, const char *s) { memcpy(d, s, 1); }
)c",
                                          {"-std=c11"}, "input.c");
  ASSERT_TRUE(AST);
  auto Extractor =
      makeTUSummaryExtractor(UnsafetyScoreEntitySummary::Name.str(), Builder);
  Extractor->HandleTranslationUnit(AST->getASTContext());
  // The Safe Buffers model only reports calls to libc functions in C++.
  EXPECT_THAT(obligationsOf("c"), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, SafeBuffersOptOutIsUnsafe) {
  WithPreprocessor = true;
  extract(R"cpp(
void *memcpy(void *, const void *, unsigned long);
void optOut(char *d, const char *s, int i) {
#pragma clang unsafe_buffer_usage begin
  memcpy(d, s, 4);
  d[i] = 0;
#pragma clang unsafe_buffer_usage end
}
)cpp",
          {"-std=c++20", "-Wunsafe-buffer-usage"});
  // Suppressing the warning changes nothing.
  EXPECT_THAT(obligationsOf("optOut"),
              UnorderedElementsAre("bounds@5:3", "bounds@6:6=exported:0",
                                   "null@6:6", "lifetime@6:6=exported:0"));
}

// A stand-in for the parts of the standard library the tests use, in a
// system header. `ASSERT` checks the preconditions as configured: not at all,
// stopping the program (CHECKED), logging and continuing (OBSERVE), or only
// during constant evaluation (CONSTEVAL_ONLY).
constexpr StringRef StdLibHeader = R"cpp(
#pragma clang system_header
[[noreturn]] void __verbose_abort(const char *);
void __log(const char *);
#if defined(CHECKED) || defined(CHECKED_SMART)
#define ASSERT(c) \
  (__builtin_expect(static_cast<bool>(c), 1) ? (void)0 : __verbose_abort(""))
#elif defined(OBSERVE)
#define ASSERT(c) (static_cast<bool>(c) ? (void)0 : __log(""))
#elif defined(CONSTEVAL_ONLY)
#define ASSERT(c) \
  do { if (__builtin_is_constant_evaluated()) if (!(c)) __verbose_abort(""); } while (0)
#else
#define ASSERT(c) ((void)0)
#endif
// Smart pointers that check for null.
#if defined(CHECKED_SMART)
#define SMART_ASSERT(c) ASSERT(c)
#else
#define SMART_ASSERT(c) ((void)0)
#endif
namespace std {
inline namespace __1 {
template <typename T> struct vector {
  T *data_;
  unsigned long size_;
  T &operator[](unsigned long n) { ASSERT(n < size_); return data_[n]; }
  T &front() { ASSERT(size_ != 0); return data_[0]; }
  T &at(unsigned long n);
};
template <typename T, unsigned long N> struct array {
  T elems[N];
  T &operator[](unsigned long n) { ASSERT(n < N); return elems[n]; }
};
template <typename T> struct span {
  T *data_;
  unsigned long size_;
  span(T *p, unsigned long n) : data_(p), size_(n) {}
  T &operator[](unsigned long n) { ASSERT(n < size_); return data_[n]; }
};
template <typename T> struct optional {
  T value_;
  bool engaged_;
  T &operator*() { ASSERT(engaged_); return value_; }
  T *operator->() { ASSERT(engaged_); return &value_; }
};
template <typename T> struct unique_ptr {
  T *p_;
  T &operator*() const { SMART_ASSERT(p_); return *p_; }
  T *operator->() const { return p_; }
};
} // namespace __1
} // namespace std
)cpp";

constexpr StringRef StdLibUse = R"cpp(
#include "std.h"
struct S { unsigned m; };
unsigned library(std::vector<unsigned> &v, std::array<unsigned, 3> &a,
                 std::optional<S> &o, std::unique_ptr<S> &u, unsigned *p,
                 unsigned i) {
  std::span<unsigned> s(p, i);
  return v[i] + v.front() + v.at(i) + a[i] + a[2] + s[i] + (*o).m + o->m +
         (*u).m + u->m;
}
)cpp";

struct UnsafetyScoreLibraryTest : UnsafetyScoreExtractorTest {
  /// Extracts \p Use with the library configured by \p Define, and
  /// \returns the obligations of \p Function.
  std::vector<std::string> library(StringRef Define = "",
                                   StringRef Use = StdLibUse,
                                   StringRef Function = "library") {
    std::vector<std::string> Args = {"-std=c++20", "-I/sys"};
    if (!Define.empty())
      Args.push_back(("-D" + Define).str());
    AST = tooling::buildASTFromCodeWithArgs(
        Use, Args, "input.cc", "clang-tool",
        std::make_shared<PCHContainerOperations>(),
        tooling::getClangStripDependencyFileAdjuster(),
        {{"/sys/std.h", StdLibHeader.str()}});
    if (!AST) {
      ADD_FAILURE() << "failed to build the AST";
      return {};
    }
    auto Extractor =
        makeTUSummaryExtractor(UnsafetyScoreEntitySummary::Name.str(), Builder);
    Extractor->HandleTranslationUnit(AST->getASTContext());
    return obligationsOf(Function);
  }
};

constexpr StringRef OwnerUse = R"cpp(
#include "std.h"
struct S { unsigned m; };
struct [[gsl::Owner]] Box {
  std::unique_ptr<S> u;
  unsigned get() { return (*u).m; }
};
)cpp";

TEST_F(UnsafetyScoreLibraryTest, OwnerInvariantOfUncheckedSmartPointer) {
  EXPECT_THAT(library("", OwnerUse, "Box::get"),
              ElementsAre("null@6:28=owner-invariant"));
}

TEST_F(UnsafetyScoreLibraryTest, HardeningWinsOverOwnerInvariant) {
  // A library that checks for null traps it, and the class is not trusted.
  EXPECT_THAT(library("CHECKED_SMART", OwnerUse, "Box::get"),
              ElementsAre("null@6:28=hardening"));
  const UnsafetyScoreEntitySummary *Get = summaryOf(declNamed("Box::get"));
  ASSERT_TRUE(Get);
  for (const Obligation &O : Get->Obligations)
    EXPECT_FALSE(O.Trusts);
}

TEST_F(UnsafetyScoreLibraryTest, UncheckedLibrary) {
  // `at` throws instead. Only the constant index into `std::array` is known
  // to be within bounds. Dereferencing `u` makes it known to be non-null.
  // Indexing the span (a view) is accessing what it views; its non-const
  // `operator[]` may change it, so what it views is computed from the
  // parameters (`p`, which it is constructed from) some other way than
  // copying them.
  EXPECT_THAT(library(),
              UnorderedElementsAre("bounds@7:23", "bounds@8:13", "bounds@8:19",
                                   "bounds@8:42", "bounds@8:49=constant-index",
                                   "bounds@8:56", "lifetime@8:56=opaque:4",
                                   "precondition@8:61", "precondition@8:70",
                                   "null@9:11", "null@9:20=known-non-null"));
}

TEST_F(UnsafetyScoreLibraryTest, CheckingLibraryTraps) {
  // Smart pointers check nothing, and a span built from a pointer cannot
  // check the extent it is given.
  EXPECT_THAT(library("CHECKED"),
              UnorderedElementsAre(
                  "bounds@7:23", "bounds@8:13=hardening",
                  "bounds@8:19=hardening", "bounds@8:42=hardening",
                  "bounds@8:49=constant-index", "bounds@8:56=hardening",
                  "lifetime@8:56=opaque:4", "precondition@8:61=hardening",
                  "precondition@8:70=hardening", "null@9:11",
                  "null@9:20=known-non-null"));
}

TEST_F(UnsafetyScoreLibraryTest, ObservingLibraryDoesNotTrap) {
  for (const std::string &O : library("OBSERVE"))
    EXPECT_THAT(O, testing::Not(testing::HasSubstr("hardening")));
}

TEST_F(UnsafetyScoreLibraryTest, CheckingOnlyConstantEvaluationDoesNotTrap) {
  for (const std::string &O : library("CONSTEVAL_ONLY"))
    EXPECT_THAT(O, testing::Not(testing::HasSubstr("hardening")));
}

TEST_F(UnsafetyScoreLibraryTest, OnlySystemHeadersAreTrusted) {
  // The same classes in the main file are not trusted to check anything, and
  // the library's own code is not scored.
  extract(("#define CHECKED\n" + StdLibHeader +
           StdLibUse.substr(StdLibUse.find("struct S")))
              .str());
  for (const std::string &O : obligationsOf("library"))
    EXPECT_THAT(O, testing::Not(testing::HasSubstr("hardening")));
}

// Views and smart pointers the Safe Buffers model and the library
// preconditions both know about.
constexpr StringRef ViewsHeader = R"cpp(
#pragma clang system_header
namespace std {
template <typename T> struct wrap_iter { T *p; };
template <typename T> struct span {
  span(T *p, unsigned long n);
  span(wrap_iter<T> it, unsigned long n);
};
template <typename C> struct basic_string_view {
  basic_string_view(const C *p, unsigned long n);
};
using string_view = basic_string_view<char>;
template <typename T> struct unique_ptr;
template <typename T> struct unique_ptr<T[]> {
  T &operator[](unsigned long i) const;
};
} // namespace std
)cpp";

TEST_F(UnsafetyScoreExtractorTest, SafeBuffersContainersChargedOnce) {
  AST = tooling::buildASTFromCodeWithArgs(
      R"cpp(
#include "views.h"
unsigned views(unsigned *p, std::wrap_iter<unsigned> it, unsigned long n,
               const char *s, std::unique_ptr<unsigned[]> &u) {
  std::span<unsigned> a(p, n);
  std::span<unsigned> b(it, n);
  std::string_view v(s, n);
  return u[n];
}
)cpp",
      {"-std=c++20", "-I/sys"}, "input.cc", "clang-tool",
      std::make_shared<PCHContainerOperations>(),
      tooling::getClangStripDependencyFileAdjuster(),
      {{"/sys/views.h", ViewsHeader.str()}});
  ASSERT_TRUE(AST);
  auto Extractor =
      makeTUSummaryExtractor(UnsafetyScoreEntitySummary::Name.str(), Builder);
  Extractor->HandleTranslationUnit(AST->getASTContext());
  // The constructions from a pointer and the subscript are library
  // preconditions; only the span built from an iterator is not. Indexing a
  // smart pointer dereferences it.
  EXPECT_THAT(obligationsOf("views"),
              UnorderedElementsAre("bounds@5:23", "bounds@6:23", "bounds@7:20",
                                   "bounds@8:13", "null@8:13"));
}

/// \returns the obligations of category \p Category among \p Obligations.
std::vector<std::string> ofCategory(const std::vector<std::string> &Obligations,
                                    StringRef Category) {
  std::vector<std::string> Result;
  for (const std::string &O : Obligations)
    if (StringRef(O).starts_with((Category + "@").str()))
      Result.push_back(O);
  return Result;
}

/// \returns the Lifetime obligations among \p Obligations.
std::vector<std::string>
lifetimes(const std::vector<std::string> &Obligations) {
  return ofCategory(Obligations, "lifetime");
}

const std::vector<std::string> LifetimeSafetyArgs = {"-std=c++20",
                                                     "-Wlifetime-safety"};

TEST_F(UnsafetyScoreExtractorTest, LifetimeSafetyDischargesLocalBorrows) {
  extract(R"cpp(
struct S { int m; };
int local() { int x = 0; int *p = &x; return *p; }
int member() { S s{}; S *p = &s; int *q = &s.m; return p->m + *q; }
int reference() { int x = 0; int &r = x; int *p = &r; return *p; }
int extended() { const int &r = 5; const int *p = &r; return *p; }
int branches(bool c) { int x = 0, y = 1; int *p = c ? &x : &y; return *p; }
int copies() { int x = 0; int *p = &x; int *q = p; return q[0] + *p; }
)cpp",
          LifetimeSafetyArgs);
  EXPECT_THAT(lifetimes(obligationsOf("local")),
              ElementsAre("lifetime@3:46=lifetime-safety"));
  EXPECT_THAT(lifetimes(obligationsOf("member")),
              ElementsAre("lifetime@4:57=lifetime-safety",
                          "lifetime@4:63=lifetime-safety"));
  EXPECT_THAT(lifetimes(obligationsOf("reference")),
              ElementsAre("lifetime@5:62=lifetime-safety"));
  EXPECT_THAT(lifetimes(obligationsOf("extended")),
              ElementsAre("lifetime@6:62=lifetime-safety"));
  EXPECT_THAT(lifetimes(obligationsOf("branches")),
              ElementsAre("lifetime@7:71=lifetime-safety"));
  EXPECT_THAT(lifetimes(obligationsOf("copies")),
              ElementsAre("lifetime@8:62=lifetime-safety",
                          "lifetime@8:66=lifetime-safety"));
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeSafetyInLoops) {
  extract(R"cpp(
int each(int n) {
  int s = 0;
  for (int i = 0; i < n; ++i) { int x = i; int *p = &x; s += *p; }
  int *q = nullptr;
  for (int i = 0; i < n; ++i) { int x = i; q = &x; s += *q; }
  return s;
}
int walk() {
  int arr[3] = {};
  int s = 0;
  for (int *p = arr; p != arr + 3; ++p)
    s += *p;
  return s;
}
int previous(int n) {
  int s = 0;
  int *q = nullptr;
  for (int i = 0; i < n; ++i) {
    int x = i;
    if (q)
      s += *q;
    q = &x;
  }
  return s;
}
)cpp",
          LifetimeSafetyArgs);
  EXPECT_THAT(lifetimes(obligationsOf("each")),
              ElementsAre("lifetime@4:62=lifetime-safety",
                          "lifetime@6:57=lifetime-safety"));
  EXPECT_THAT(lifetimes(obligationsOf("walk")),
              ElementsAre("lifetime@13:10=lifetime-safety"));
  // `q` points to the `x` of the previous iteration, which has ended: the use
  // the analysis reports is one more obligation.
  EXPECT_THAT(lifetimes(obligationsOf("previous")),
              ElementsAre("lifetime@22:12", "lifetime@22:12#1"));
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeSafetyNeedsTheWarning) {
  extract(R"cpp(
int local() { int x = 0; int *p = &x; return *p; }
)cpp");
  EXPECT_THAT(lifetimes(obligationsOf("local")), ElementsAre("lifetime@2:46"));
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeSafetyNeedsTheWarningAtTheFunction) {
  extract(R"cpp(
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wlifetime-safety-use-after-scope"
int ignored() { int x = 0; int *p = &x; return *p; }
#pragma clang diagnostic pop
int ignoredAtUse() {
  int x = 0; int *p = &x;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wlifetime-safety"
  return *p;
#pragma clang diagnostic pop
}
)cpp",
          LifetimeSafetyArgs);
  // Where Sema decides to check. A pragma within the function changes
  // nothing: the analysis still tells the score whatever it finds there.
  EXPECT_THAT(lifetimes(obligationsOf("ignored")),
              ElementsAre("lifetime@4:48"));
  EXPECT_THAT(lifetimes(obligationsOf("ignoredAtUse")),
              ElementsAre("lifetime@10:10=lifetime-safety"));
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeSafetyOnlyTheWarningsAboutUses) {
  // The analysis runs, but would not warn about a use after scope.
  extract(R"cpp(
int local() { int x = 0; int *p = &x; return *p; }
)cpp",
          {"-std=c++20", "-Wlifetime-safety-return-stack-addr"});
  EXPECT_THAT(lifetimes(obligationsOf("local")), ElementsAre("lifetime@2:46"));
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeSafetyLargeFunctionsAreSkipped) {
  std::vector<std::string> Args = LifetimeSafetyArgs;
  Args.push_back("-Xclang");
  Args.push_back("-lifetime-safety-max-cfg-blocks=1");
  extract(R"cpp(
int local() { int x = 0; int *p = &x; return *p; }
int scope() { int *p; { int x = 0; p = &x; } return *p; }
)cpp",
          Args);
  // Sema skips them, so nothing is credited; but the score's own run does
  // not, so what it reports is charged the same.
  EXPECT_THAT(lifetimes(obligationsOf("local")), ElementsAre("lifetime@2:46"));
  EXPECT_THAT(lifetimes(obligationsOf("scope")),
              ElementsAre("lifetime@3:53", "lifetime@3:53#1"));
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeSafetyOnlyTracksLocalBorrows) {
  extract(R"cpp(
int *call();
int *pass(int *p [[clang::lifetimebound]]);
int g;
struct S { int *p; int m; int f(); };
int param(int *p) { return *p; }
int fromCall() { int *p = call(); return *p; }
int fromNew() { int *p = new int(1); return *p; }
int loaded(int **pp) { int *p = *pp; return *p; }
int element() { int x = 0, y = 0; int *a[2] = {&x, &y}; int *p = a[0]; return *p; }
int field(S s) { int *p = s.p; return *p; }
int global() { int *p = &g; return *p; }
int ga[2];
int globalArray() { int *p = &ga[1]; return *p; }
struct [[gsl::Owner(int)]] Vec { int &at(int) [[clang::lifetimebound]]; };
Vec gv;
void touch();
int globalOwner() { int *p = &gv.at(0); touch(); return *p; }
int partial(bool c) { int x = 0; int *p = c ? &x : call(); return *p; }
int reassigned(bool c) { int x = 0; int *p = &x; if (c) p = call(); return *p; }
int later() { int x = 0; int *p = &x; int s = *p; p = call(); return s + *p; }
int loop(int *const *a, int n) {
  int x = 0, s = 0;
  int *p = &x;
  for (int i = 0; i < n; ++i) { s += *p; p = a[i]; }
  return s;
}
struct Node { Node *next; int v; };
int list(Node *h) {
  Node head{h, 0};
  int s = 0;
  for (Node *n = &head; n; n = n->next) s += n->v;
  return s;
}
int &lookup(int);
int either(bool c) { int d = 0; int *p = c ? &d : &lookup(1); return *p; }
int maybeUnset(bool c) { int x = 0; int *p; if (c) p = &x; return *p; }
int null() { int *p = nullptr; return *p; }
int nullOrLocal(bool c) { int x = 0; int *p = nullptr; if (c) p = &x; return *p; }
int addressTaken() { int x = 0; int *p = &x; int **pp = &p; *pp = &x; return *p; }
int captured() { int x = 0; int *p = &x; auto l = [&] { return *p; }; return *p + l(); }
int laundered() { int x = 0; int *p = (int *)(unsigned long)&x; return *p; }
int S::f() { int *q = &m; return *q; }
)cpp",
          LifetimeSafetyArgs);
  // What a static owner owns is not static storage: any call may change it.
  // Nor is a pointer some value the analysis does not model (which holds no
  // loan) flows into, next to local borrows: on some path (`partial`,
  // `reassigned`, `either`), after the dereference (`later`, both
  // dereferences), in a loop (`loop`, `list`).
  for (StringRef Name :
       {"param", "fromCall", "fromNew", "loaded", "element", "field", "null",
        "laundered", "f", "operator()", "globalOwner", "partial", "reassigned",
        "later", "loop", "list", "either"})
    for (const std::string &O : lifetimes(obligationsOf(Name)))
      EXPECT_THAT(O, testing::Not(testing::HasSubstr("lifetime-safety")))
          << Name.str();
  // Static storage (an element of a static array too) does not end. The
  // analysis' loan sets only hold what it
  // models: an uninitialized pointer, an alias it does not follow or a
  // capture by reference are not seen (estimates the score accepts). A null
  // pointer constant flowing in is no unmodeled value.
  for (StringRef Name : {"global", "globalArray", "maybeUnset", "nullOrLocal",
                         "addressTaken", "captured"})
    for (const std::string &O : lifetimes(obligationsOf(Name)))
      EXPECT_THAT(O, testing::HasSubstr("lifetime-safety")) << Name.str();
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeSafetyKeepsViolationsUnsafe) {
  extract(R"cpp(
struct T { ~T(); int m; };
struct [[gsl::Owner]] Vec {
  Vec(); ~Vec();
  int *data() const;
  int &operator[](int) const;
  void push_back(int);
};
int scope() { int *p; { int x = 0; p = &x; } return *p; }
int destroyed() { T t; T *p = &t; t.~T(); return p->m; }
int contents() { Vec v; int *p = v.data(); int *q = &v[0]; return *p + *q; }
int jumps() {
  int x = 0;
  int *p = &x;
again:
  if (x)
    return *p;
  {
    int y = 1;
    p = &y;
    x = 1;
    goto again;
  }
}
)cpp",
          LifetimeSafetyArgs);
  // Each use the analysis reports, out of scope or after the explicit
  // destructor call, is one more obligation.
  EXPECT_THAT(lifetimes(obligationsOf("scope")),
              ElementsAre("lifetime@9:53", "lifetime@9:53#1"));
  EXPECT_THAT(lifetimes(obligationsOf("destroyed")),
              ElementsAre("lifetime@10:51", "lifetime@10:53"));
  // What an owner owns may be invalidated by operations the analysis does not
  // see.
  EXPECT_THAT(lifetimes(obligationsOf("contents")),
              ElementsAre("lifetime@11:67", "lifetime@11:72"));
  EXPECT_THAT(lifetimes(obligationsOf("jumps")),
              ElementsAre("lifetime@17:12", "lifetime@17:12#1"));
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeSafetyReportedBorrowsStayUnsafe) {
  extract(R"cpp(
int reported(int n) {
  int s = 0;
  int *q = nullptr;
  for (int i = 0; i < n; ++i) {
    int x = i;
    int *p = &x;
    s += *p;
    if (q)
      s += *q;
    q = p;
  }
  return s;
}
)cpp",
          LifetimeSafetyArgs);
  // `*p` cannot dangle, but the analysis reports the borrow of `x` it holds,
  // which `q` still holds in the next iteration.
  EXPECT_THAT(
      lifetimes(obligationsOf("reported")),
      ElementsAre("lifetime@8:10", "lifetime@10:12", "lifetime@10:12#1"));
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeBoundResultsAreTracked) {
  extract(R"cpp(
int *pickp(int *p [[clang::lifetimebound]]);
int &pick(int &x [[clang::lifetimebound]]);
int *plain(int *p);
const int *pickc(const int *a [[clang::lifetimebound]], const int *b);
struct S { int v; int *get() [[clang::lifetimebound]]; void reset(); };
int direct() { int x = 0; return *pickp(&x); }
int copied() { int x = 0; int *q = pickp(&x); return *q; }
int reference() { int x = 0; int *p = &pick(x); return *p; }
int object() { S s{}; return *s.get(); }
int invalidated() { S s{}; int *p = s.get(); s.reset(); return *p; }
int dangling() { int *r; { int x = 0; r = pickp(&x); } return *r; }
int unannotated() { int x = 0; return *plain(&x); }
int other() { int x = 0, y = 0; return *pickc(&x, &y); }
int nested() { int x = 0; return *pickp(pickp(&x)); }
)cpp",
          LifetimeSafetyArgs);
  // What a call returns for a `lifetimebound` parameter (or object) borrows
  // what that argument does: credited while it is alive, directly or through
  // a variable holding it, trusting the annotations as the analysis does
  // (naming no callee).
  EXPECT_THAT(lifetimes(obligationsOf("direct")),
              ElementsAre("lifetime@7:34=lifetime-safety"));
  EXPECT_THAT(trustsOf("direct"), IsEmpty());
  EXPECT_THAT(lifetimes(obligationsOf("copied")),
              ElementsAre("lifetime@8:54=lifetime-safety"));
  EXPECT_THAT(lifetimes(obligationsOf("reference")),
              ElementsAre("lifetime@9:56=lifetime-safety"));
  EXPECT_THAT(lifetimes(obligationsOf("object")),
              ElementsAre("lifetime@10:30=lifetime-safety"));
  EXPECT_THAT(trustsOf("object"), IsEmpty());
  // The result of a call ending what it borrows dangles (reported);
  // nothing propagates through an unannotated call.
  EXPECT_THAT(lifetimes(obligationsOf("dangling")),
              ElementsAre("lifetime@12:63", "lifetime@12:63#1"));
  EXPECT_THAT(lifetimes(obligationsOf("unannotated")),
              ElementsAre("lifetime@13:39"));
  // Only the argument for the `lifetimebound` parameter is borrowed.
  EXPECT_THAT(lifetimes(obligationsOf("other")),
              ElementsAre("lifetime@14:40=lifetime-safety"));
  EXPECT_THAT(lifetimes(obligationsOf("nested")),
              ElementsAre("lifetime@15:34=lifetime-safety"));
  // What the analysis does not see invalidate is credited (an estimate).
  EXPECT_THAT(lifetimes(obligationsOf("invalidated")),
              ElementsAre("lifetime@11:64=lifetime-safety"));
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeBoundOfReportedUsesIsNotCredited) {
  extract(R"cpp(
int *deref(int **pp [[clang::lifetimebound]]);
int dangling() { int *x; { int y = 1; x = &y; } int *r = deref(&x); return *r; }
int alive() { int y = 1; int *x = &y; return *deref(&x); }
)cpp",
          LifetimeSafetyArgs);
  // `x` dangles where it is given to `deref`, which the analysis reports:
  // nothing in the function is credited, and the use it reports is charged.
  EXPECT_THAT(lifetimes(obligationsOf("dangling")),
              ElementsAre("lifetime@3:76", "lifetime@3:64"));
  EXPECT_THAT(lifetimes(obligationsOf("alive")),
              ElementsAre("lifetime@4:46=lifetime-safety"));
}

const char *const LifetimeBoundDefinitions = R"cpp(
int *pickp(int *p [[clang::lifetimebound]]) { return p; }
struct S {
  int v;
  int *get() [[clang::lifetimebound]] { return &v; }
};
int *either(int *a [[clang::lifetimebound]], int *b, bool c) {
  return c ? a : b;
}
int *unused(int *a [[clang::lifetimebound]], int *b) { return b; }
)cpp";

TEST_F(UnsafetyScoreExtractorTest, LifetimeBoundAnnotationsAreListed) {
  extract(LifetimeBoundDefinitions, LifetimeSafetyArgs);
  // Trusted unchecked, whatever the warnings say: listed for review.
  EXPECT_THAT(annotationsOf("pickp"), ElementsAre("lifetimebound:0=trusted"));
  EXPECT_THAT(annotationsOf("get"), ElementsAre("lifetimebound:this=trusted"));
  EXPECT_THAT(annotationsOf("either"), ElementsAre("lifetimebound:0=trusted"));
  EXPECT_THAT(annotationsOf("unused"), ElementsAre("lifetimebound:0=trusted"));
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeBoundReturnsAreArgumentExports) {
  extract(R"cpp(
struct Foo { int x; };
template <class T> T *as(void *p [[clang::lifetimebound]]) {
  return static_cast<T *>(p);
}
template <class T> T *cast(void *p) { return static_cast<T *>(p); }
int annotated(void *a) { return as<Foo>(a)->x; }
int unannotated(void *a) { return cast<Foo>(a)->x; }
void use(Foo *);
void forwarded(void *a) { use(as<Foo>(a)); }
)cpp",
          LifetimeSafetyArgs);
  // An argument export, trusting the callee's annotations unchecked.
  EXPECT_THAT(lifetimes(obligationsOf("annotated")),
              ElementsAre("lifetime@7:43=exported:0"));
  EXPECT_THAT(trustsOf("annotated"), IsEmpty());
  EXPECT_THAT(lifetimes(obligationsOf("unannotated")),
              ElementsAre("lifetime@8:47=opaque:0"));
  // What the call returns forwards the parameter, as the parameter would.
  EXPECT_THAT(callsOf("forwarded"),
              ElementsAre("direct:use@10:27 0:forwards=0",
                          "direct:as@10:31 0:forwards=0"));
}

TEST_F(UnsafetyScoreExtractorTest, FieldsOfAggregateParametersAreOpaque) {
  extract(R"cpp(
struct Box { int *p; int n; };
struct Pair { Box a; int *q; };
int unbox(Box b) { return *b.p; }
int nested(Pair p) { return *p.a.p + *p.q; }
void top() { int w = 1; unbox(Box{&w}); }
)cpp",
          LifetimeSafetyArgs);
  // A pointer field of a by-value parameter is what the caller passed, but
  // what a call knows about a struct is not looked into: charged at the
  // calls.
  EXPECT_THAT(lifetimes(obligationsOf("unbox")),
              ElementsAre("lifetime@4:27=opaque:0"));
  EXPECT_THAT(lifetimes(obligationsOf("nested")),
              ElementsAre("lifetime@5:29=opaque:0", "lifetime@5:38=opaque:0"));
  EXPECT_THAT(callsOf("top"), ElementsAre("direct:unbox@6:25"));
}

/// Views of the library (`[[gsl::Pointer]]`, as clang infers for `std::span`,
/// `std::basic_string_view` and the iterators of the containers), in a
/// system header.
constexpr StringRef ViewLibrary = R"cpp(
# 1 "views.h" 3
namespace std {
template <class T> struct wrap_iter {
  T *p;
  T &operator*() const { return *p; } wrap_iter &operator++() { ++p; return *this; } bool operator!=(const wrap_iter &o) const { return p != o.p; }
};
template <class T> struct vector {
  typedef wrap_iter<T> iterator;
  iterator begin() [[clang::lifetimebound]];
};
template <class T> class span {
  T *data_;
  unsigned long size_;
public:
  template <unsigned long N> span(T (&a)[N]) : data_(a), size_(N) {}
  span(T *p, unsigned long n) : data_(p), size_(n) {}
  T &operator[](unsigned long i) const { return data_[i]; }
  T &front() const { return data_[0]; }
  T *data() const { return data_; }
  unsigned long size() const { return size_; } wrap_iter<T> begin() const { return {data_}; } wrap_iter<T> end() const { return {data_ + size_}; }
};
template <class C> class basic_string_view {
  const C *data_;
public:
  basic_string_view(const C *s) : data_(s) {}
  const C &at(unsigned long i) const { return data_[i]; }
};
using string_view = basic_string_view<char>;
} // namespace std
# 31 "input.cc" 1
)cpp";

TEST_F(UnsafetyScoreExtractorTest, AccessesThroughViewsHaveLifetime) {
  extract((ViewLibrary + R"cpp(
int raw() { int a[4] = {}; int *p = a; return p[1]; }
int view() { int a[4] = {}; std::span<int> s = a; return s[1] + s.front(); }
int literal() { std::string_view v = "ab"; return v.at(1); }
int viaData() { int a[4] = {}; std::span<int> s = a; return *s.data(); }
int param(std::span<int> s) { return s[0] + (int)s.size(); }
int copied(std::span<int> s) { std::span<int> t = s; return t[0]; }
int changed(std::span<int> s, std::span<int> o) { s = o; return s[0]; }
int iterated(std::vector<int> &v) { return *v.begin(); }
int pointed(int *p) { std::span<int> s(p, 2); return s[1]; }
)cpp")
              .str(),
          LifetimeSafetyArgs);
  // Indexing a span is as indexing a pointer: proven where the span views a
  // live local array. No credit for a view of a string literal at the
  // access, as for a pointer to one.
  EXPECT_THAT(lifetimes(obligationsOf("raw")),
              ElementsAre("lifetime@33:50=lifetime-safety"));
  EXPECT_THAT(lifetimes(obligationsOf("view")),
              ElementsAre("lifetime@34:61=lifetime-safety",
                          "lifetime@34:67=lifetime-safety"));
  EXPECT_THAT(lifetimes(obligationsOf("literal")),
              ElementsAre("lifetime@35:53"));
  // What `data()` returns is a pointer, whose dereference is charged (and
  // proven, as the analysis trusts what clang infers of the view); the call
  // is no access of its own.
  EXPECT_THAT(lifetimes(obligationsOf("viaData")),
              ElementsAre("lifetime@36:61=lifetime-safety"));
  // A span parameter (or a copy of it, or a span of a pointer parameter) is
  // the parameter's: exported to the calls. A const member function of the
  // span neither changes it nor ends what it views; an assignment changes
  // it.
  EXPECT_THAT(lifetimes(obligationsOf("param")),
              ElementsAre("lifetime@37:41=exported:0"));
  EXPECT_THAT(lifetimes(obligationsOf("copied")),
              ElementsAre("lifetime@38:64=exported:0"));
  EXPECT_THAT(lifetimes(obligationsOf("changed")),
              ElementsAre("lifetime@39:68=opaque:0"));
  EXPECT_THAT(lifetimes(obligationsOf("pointed")),
              ElementsAre("lifetime@41:57=exported:0"));
  // An iterator is a view; what `begin()` returns borrows from the
  // container, trusting its annotation.
  EXPECT_THAT(lifetimes(obligationsOf("iterated")),
              ElementsAre("lifetime@40:44=exported:0"));
  EXPECT_THAT(trustsOf("iterated"), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, ViewsAreDecidedAtCalls) {
  extract((ViewLibrary + R"cpp(
int param(std::span<int> s) { return s[0]; }
int forward(std::span<int> s) { return param(s); }
static int G[4];
int callers(int *p) {
  int a[4] = {};
  return param(a) + param(G) + param(std::span<int>(p, 4)) + forward(a);
}
)cpp")
              .str(),
          LifetimeSafetyArgs);
  // A view of a live local array is credited, one of static storage decides
  // it too; a parameter forwards it. (The local array is used in an
  // expression with `p`, but only through integers, which hold no pointer.)
  EXPECT_THAT(callsOf("forward"),
              ElementsAre("direct:param@34:40 0:forwards=0"));
  EXPECT_THAT(callsOf("callers"),
              ElementsAre("direct:param@38:10 0:live",
                          "direct:param@38:21 0:live:static",
                          "direct:param@38:32 0:forwards=0",
                          "direct:forward@38:62 0:live"));
}

TEST_F(UnsafetyScoreExtractorTest, RangeForOverViewsHasLifetime) {
  extract((ViewLibrary + R"cpp(
int ranged() { int a[4] = {}; std::span<int> s = a; int r = 0; for (int x : s) r += x; return r + s[0]; }
int param(std::span<int> s) { int r = 0; for (int x : s) r += x; return r; }
void grow(int *);
int ended() { int r = 0; std::span<int> *p; { int a[4] = {}; std::span<int> s = a; p = &s; } for (int x : *p) r += x; return r; }
int array() { int a[4] = {}; int r = 0; for (int x : a) r += x; return r; }
)cpp")
              .str(),
          LifetimeSafetyArgs);
  // A range-based for over a view is one access through it, decided as
  // one: credited if what the view borrows where the loop reads it is local
  // storage, exported for a view parameter. The analysis reports a view
  // read after its scope. Iterating over an array is free.
  EXPECT_THAT(lifetimes(obligationsOf("ranged")),
              ElementsAre("lifetime@33:75=lifetime-safety",
                          "lifetime@33:102=lifetime-safety"));
  EXPECT_THAT(lifetimes(obligationsOf("param")),
              ElementsAre("lifetime@34:53=exported:0"));
  for (const std::string &O : lifetimes(obligationsOf("ended")))
    EXPECT_THAT(O, testing::Not(testing::HasSubstr("lifetime-safety")));
  EXPECT_THAT(lifetimes(obligationsOf("array")), ElementsAre());
}

TEST_F(UnsafetyScoreExtractorTest, PointersBoundToReferencesAreDecidedAtCalls) {
  extract(R"cpp(
int deref(int *const &p) { return *p; }
int plain() { int x = 0; int *p = &x; return deref(p); }
)cpp",
          LifetimeSafetyArgs);
  // The pointer a reference argument designates is what the call is given.
  EXPECT_THAT(callsOf("plain"), ElementsAre("direct:deref@3:46 0:live"));
}

TEST_F(UnsafetyScoreExtractorTest, ViewAccessorsExportForTheObject) {
  extract(R"cpp(
struct [[gsl::Pointer(int)]] View {
  int *p;
  int &operator[](unsigned i) const { return p[i]; }
  int &get() { return *p; }
  int &at(unsigned i) const { return (*this)[i]; }
  int &set();
};
int user(View v) { return v[0]; }
int other[4];
int &View::set() { p = other; return (*this)[0]; }
)cpp",
          LifetimeSafetyArgs);
  // A const member function of a view of the scored code dereferencing its
  // pointer field accesses what the view views where it is called: exported
  // for the object, charged at the calls. A non-const one may change the
  // view first: charged in its body.
  EXPECT_THAT(lifetimes(obligationsOf("operator[]")),
              ElementsAre("lifetime@4:49=opaque:this"));
  EXPECT_THAT(lifetimes(obligationsOf("get")), ElementsAre("lifetime@5:23"));
  // A view passed by value is what it views: the call forwards it.
  EXPECT_THAT(callsOf("user"),
              ElementsAre("direct:View::operator[]@9:30 this:forwards=0"));
  // So does an accessor calling another on its object; a non-const method
  // may have changed what it views: it takes only the escapes into it.
  EXPECT_THAT(callsOf("at"),
              ElementsAre("direct:View::operator[]@6:47 this:forwards=this"));
  EXPECT_THAT(callsOf("set"),
              ElementsAre("direct:View::operator[]@11:47 this:opaque=this"));
}

TEST_F(UnsafetyScoreExtractorTest, ConstMethodsOfViewsWithMutableParts) {
  extract(R"cpp(
struct Cache { mutable int *last; };
struct Plain { int *last; };
struct [[gsl::Pointer(int)]] Cached { int *p; Cache c; int size() const; };
struct [[gsl::Pointer(int)]] View { int *p; Plain c; int size() const; };
int use(Cached v);
int use(View v);
int cached(Cached v) { v.size(); return use(v); }
int view(View v) { v.size(); return use(v); }
)cpp");
  // A const member function does not change a view, unless the view (or a
  // member of it) has a mutable field: then the view passed on is only
  // computed from the parameter.
  EXPECT_THAT(callsOf("cached"), Contains(testing::HasSubstr("0:opaque=0")));
  EXPECT_THAT(callsOf("view"), Contains(testing::HasSubstr("0:forwards=0")));
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeSafetyInLambdas) {
  extract(R"cpp(
int outer() {
  int x = 0;
  int *p = &x;
  auto l = [p] { int y = 0; int *q = &y; return *q + *p; };
  int z = 0;
  int *r = &z;
  auto m = [r] {};
  return l() + *p + *r;
}
)cpp",
          LifetimeSafetyArgs);
  // The call operator is analyzed on its own: its copy of `p` is a member.
  EXPECT_THAT(lifetimes(obligationsOf("outer")),
              ElementsAre("lifetime@9:16=lifetime-safety",
                          "lifetime@9:21=lifetime-safety"));
  EXPECT_THAT(lifetimes(obligationsOf("operator()")),
              ElementsAre("lifetime@5:49=lifetime-safety",
                          "lifetime@5:54=opaque:this"));
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeSafetyCapturesByCopy) {
  extract(R"cpp(
int copied() {
  int x = 0;
  int *p = &x;
  int n = 1;
  auto l = [n] { return n; };
  return l() + *p;
}
)cpp",
          LifetimeSafetyArgs);
  // A closure holding no address of a local ends nothing.
  EXPECT_THAT(lifetimes(obligationsOf("copied")),
              ElementsAre("lifetime@7:16=lifetime-safety"));
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeSafetyInBlocks) {
  extract(R"cpp(
int withBlock() {
  int (^b)(void) = ^{ int x = 0; int *p = &x; return *p; };
  return b();
}
)cpp",
          {"-std=c++20", "-fblocks", "-Wlifetime-safety"});
  // Blocks are analyzed on their own, but charged to the enclosing function.
  EXPECT_THAT(lifetimes(obligationsOf("withBlock")),
              ElementsAre("lifetime@3:54"));
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeSafetyInC) {
  AST = tooling::buildASTFromCodeWithArgs(R"c(
int c(void) { int x = 0; int *p = &x; return *p; }
)c",
                                          {"-std=c11", "-Wlifetime-safety"},
                                          "input.c");
  ASSERT_TRUE(AST);
  auto Extractor =
      makeTUSummaryExtractor(UnsafetyScoreEntitySummary::Name.str(), Builder);
  Extractor->HandleTranslationUnit(AST->getASTContext());
  EXPECT_THAT(lifetimes(obligationsOf("c")),
              ElementsAre("lifetime@2:46=lifetime-safety"));
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeSafetyInCIsChargedWithoutIt) {
  // Sema does not run the analysis on C then, so nothing is credited; the
  // score still charges what its own run reports.
  AST = tooling::buildASTFromCodeWithArgs(
      R"c(
int c(void) { int x = 0; int *p = &x; return *p; }
int scope(void) { int *p; { int x = 0; p = &x; } return *p; }
)c",
      {"-std=c11", "-Wlifetime-safety", "-fno-lifetime-safety-c"}, "input.c");
  ASSERT_TRUE(AST);
  auto Extractor =
      makeTUSummaryExtractor(UnsafetyScoreEntitySummary::Name.str(), Builder);
  Extractor->HandleTranslationUnit(AST->getASTContext());
  EXPECT_THAT(lifetimes(obligationsOf("c")), ElementsAre("lifetime@2:46"));
  EXPECT_THAT(lifetimes(obligationsOf("scope")),
              ElementsAre("lifetime@3:57", "lifetime@3:57#1"));
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeSafetyAtTheEndOfTheTU) {
  extract(R"cpp(
int local() { int x = 0; int *p = &x; return *p; }
)cpp",
          {"-std=c++20", "-Wlifetime-safety", "-Xclang",
           "-fexperimental-lifetime-safety-tu-analysis"});
  EXPECT_THAT(lifetimes(obligationsOf("local")),
              ElementsAre("lifetime@2:46=lifetime-safety"));
}

/// Expects that \p Name has Lifetime obligations, none of which the lifetime
/// safety analysis discharges.
#define EXPECT_NOT_PROVEN(Name)                                                \
  do {                                                                         \
    std::vector<std::string> Lifetimes = lifetimes(obligationsOf(Name));       \
    EXPECT_THAT(Lifetimes, testing::Not(IsEmpty())) << Name;                   \
    for (const std::string &O : Lifetimes)                                     \
      EXPECT_THAT(O, testing::Not(testing::HasSubstr("lifetime-safety")))      \
          << Name;                                                             \
  } while (false)

TEST_F(UnsafetyScoreExtractorTest, LifetimeSafetyRefusesExceptions) {
  extract(
      R"cpp(
void mayThrow();
int caught() {
  int y = 0;
  int *p = &y;
  try {
    int x = 0;
    p = &x;
    mayThrow();
    p = &y;
  } catch (...) {
  }
  return *p;
}
int functionTryBlock() try {
  int x = 0;
  int *p = &x;
  return *p;
} catch (...) {
  return 0;
}
)cpp",
      {"-std=c++20", "-fcxx-exceptions", "-fexceptions", "-Wlifetime-safety"});
  // The CFG has no exception edges: when `mayThrow` throws, `p` dangles.
  EXPECT_NOT_PROVEN("caught");
  EXPECT_NOT_PROVEN("functionTryBlock");
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeSafetyRefusesUnmodeledJumps) {
  extract(R"cpp(
int setjmpLike() __attribute__((returns_twice));
int indirect(int c) {
  void *target = c ? &&a : &&b;
  int x = 0;
  int *p = &x;
  goto *target;
a:
  return *p;
b:
  return 0;
}
int asmGoto() {
  int x = 0;
  int *p = &x;
  asm goto("" :::: out);
  return *p;
out:
  return 0;
}
int twice() {
  int x = 0;
  int *p = &x;
  if (setjmpLike())
    return *p;
  return 0;
}
)cpp",
          LifetimeSafetyArgs);
  EXPECT_NOT_PROVEN("indirect");
  EXPECT_NOT_PROVEN("asmGoto");
  EXPECT_NOT_PROVEN("twice");
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeSafetyIsTrusted) {
  extract(R"cpp(
struct T { ~T(); int m; int get() const; };
void end(T &t) { t.~T(); }
void observe(const T &t);
union U { int a; float b; };
int *global;
void later();
int reference() { T t; T *p = &t; end(t); return p->m; }
int observed() { T t; T *p = &t; observe(t); return p->m + t.get(); }
int unionMember() { U u; u.a = 1; int *p = &u.a; u.b = 1; return *p; }
int arithmetic() { int x = 0; int *p = &x; p = p + 1; return *p; }
int toGlobal() { int x = 0; int *p = &x; global = &x; later(); return *p; }
)cpp",
          LifetimeSafetyArgs);
  // The score does not look for what may end an object behind the
  // analysis' back (a call given it, a union member written, arithmetic
  // leaving it, which is a Bounds violation): it is an estimate, which
  // trusts the analysis. What the analysis reports is not credited.
  for (const char *Name :
       {"reference", "observed", "unionMember", "arithmetic"})
    for (const std::string &O : lifetimes(obligationsOf(Name)))
      EXPECT_THAT(O, testing::HasSubstr("lifetime-safety")) << Name;
  EXPECT_NOT_PROVEN("toGlobal");
}

/// A mock of a standard container, whose mutations the analysis models as
/// invalidating what borrows its elements, of classes with a destructor
/// declared NODELETE, of WebKit's Borrow (wtf/Borrow.h, wtf/CanBorrow.h), of
/// containers implementing CanBorrow, directly or as WTF::Vector does (through
/// private bases), and of a view.
constexpr const char *InvalidationMocks = R"cpp(
namespace std {
template <class T> struct vector {
  vector(); ~vector();
  T *data();
  void push_back(const T &);
};
template <class T> void destroy_at(T *p) { p->~T(); }
}
extern "C" void free(void *);
#define NODELETE [[clang::annotate("webkit.nodelete")]]
struct Buf { int *data() [[clang::lifetimebound]]; NODELETE ~Buf(); };
Buf::~Buf() {}
struct Undefined { int *data() [[clang::lifetimebound]]; NODELETE ~Undefined(); };
NODELETE void release(int *p) __attribute__((ownership_takes(malloc, 1))) {}
int *alloc() __attribute__((ownership_returns(malloc)));
template <class T> struct [[gsl::Pointer]] span {
  T *p;
  T &operator[](unsigned long) const;
};
namespace WTF {
class CanBorrow {
public:
  void crashIfBorrowed() const;
  bool setIsBorrowed(bool) const;
};
template <class T> class Borrow {
public:
  Borrow(T &r [[clang::lifetimebound]]);
  ~Borrow();
  T *operator->() const [[clang::lifetimebound]];
  T &get() const [[clang::lifetimebound]];
  auto begin() const [[clang::lifetimebound]] { return r.begin(); }
  auto end() const [[clang::lifetimebound]] { return r.end(); }
  decltype(auto) operator[](unsigned long i) const [[clang::lifetimebound]] {
    return r[i];
  }
private:
  T &r;
};
template <class T> Borrow<T> borrow(T &r [[clang::lifetimebound]]);
template <class T> struct Vector : CanBorrow {
  T *data() [[clang::lifetimebound]];
  ::span<T> span() [[clang::lifetimebound]];
  T *begin() [[clang::lifetimebound]];
  T *end() [[clang::lifetimebound]];
  T &operator[](unsigned long) [[clang::lifetimebound]];
};
template <class T> class VectorBufferBase : public CanBorrow {};
template <class T> class VectorBuffer : private VectorBufferBase<T> {
  using Base = VectorBufferBase<T>;
public:
  using Base::crashIfBorrowed;
  using Base::setIsBorrowed;
};
template <class T> class PrivateVector : private VectorBuffer<T> {
  using Base = VectorBuffer<T>;
public:
  using Base::setIsBorrowed;
  T *data() [[clang::lifetimebound]];
};
struct Plain {
  int *data() [[clang::lifetimebound]];
  ::span<int> span() [[clang::lifetimebound]];
};
}
using WTF::Borrow;
using WTF::borrow;
void use(span<int>);
)cpp";

/// The functions invalidating borrows, after InvalidationMocks.
constexpr const char *Invalidations = R"cpp(
int grown() { std::vector<int> v; int *p = v.data(); v.push_back(1); return *p; }
int fine() { std::vector<int> v; v.push_back(1); int *p = v.data(); return *p; }
int destroyed() { Buf b; int *p = b.data(); b.~Buf(); return *p; }
int destroyedAt() { Buf b; int *p = b.data(); std::destroy_at(&b); return *p; }
int others() { int y = 0; int *q = &y; Buf b; int *p = b.data(); b.~Buf(); return *p + *q; }
int undefined() { Undefined u; int *p = u.data(); u.~Undefined(); return *p; }
int released() { int *p = alloc(); release(p); return *p; }
int *dangling() { int x = 0; return &x; }
)cpp";

TEST_F(UnsafetyScoreExtractorTest, InvalidationsAreCharged) {
  extract(std::string(InvalidationMocks) + Invalidations, LifetimeSafetyArgs);
  // Each use the analysis reports invalidated is one more obligation, at the
  // use, and the report withdraws the credit of the function.
  EXPECT_THAT(lifetimes(obligationsOf("grown")),
              ElementsAre("lifetime@71:77", "lifetime@71:77#1"));
  EXPECT_THAT(lifetimes(obligationsOf("fine")),
              ElementsAre("lifetime@72:76=lifetime-safety"));
  // Unless what invalidates it, a destructor (called explicitly or by
  // std::destroy_at), is declared NODELETE, which is trusted unchecked (no
  // checker runs when compiling) where the annotation is, if it has a body.
  EXPECT_THAT(
      lifetimes(obligationsOf("destroyed")),
      ElementsAre("lifetime@73:62", "lifetime@73:62#1=unchecked-annotation"));
  // The trusted annotation is on the declaration in the class.
  EXPECT_THAT(trustsOf("destroyed"),
              ElementsAre("lifetime@73:62 Buf::~Buf@12:61"));
  EXPECT_THAT(
      lifetimes(obligationsOf("destroyedAt")),
      ElementsAre("lifetime@74:75", "lifetime@74:75#1=unchecked-annotation"));
  // What it trusts does not withdraw the credit of the rest of the function,
  // only of the use reported.
  EXPECT_THAT(lifetimes(obligationsOf("others")),
              ElementsAre("lifetime@75:83", "lifetime@75:88=lifetime-safety",
                          "lifetime@75:83#1=unchecked-annotation"));
  EXPECT_TRUE(summaryOf(declNamed("others"))->Definition->LifetimeVouched);
  // Not without a body, nor a function freeing what it is given.
  EXPECT_THAT(lifetimes(obligationsOf("undefined")),
              ElementsAre("lifetime@76:74", "lifetime@76:74#1"));
  EXPECT_THAT(lifetimes(obligationsOf("released")),
              ElementsAre("lifetime@77:55", "lifetime@77:55#1"));
  EXPECT_THAT(trustsOf("released"), IsEmpty());
  // A dangling borrow reported is charged too, at the return.
  EXPECT_THAT(lifetimes(obligationsOf("dangling")),
              ElementsAre("lifetime@78:37"));
  // The obligations of reported uses say which report they are, trusted or
  // not.
  EXPECT_THAT(reportedOf("grown"), ElementsAre("invalidated@71:77#1"));
  EXPECT_THAT(reportedOf("destroyed"), ElementsAre("invalidated@73:62#1"));
  EXPECT_THAT(reportedOf("dangling"), ElementsAre("dangling@78:37"));
  EXPECT_THAT(reportedOf("fine"), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, InvalidationsDoNotNeedTheWarnings) {
  // The score runs the analysis whatever the warnings: what it reports is
  // charged the same, and only the credit needs the warning.
  extract(std::string(InvalidationMocks) + Invalidations);
  EXPECT_THAT(lifetimes(obligationsOf("grown")),
              ElementsAre("lifetime@71:77", "lifetime@71:77#1"));
  EXPECT_THAT(lifetimes(obligationsOf("fine")), ElementsAre("lifetime@72:76"));
  EXPECT_THAT(
      lifetimes(obligationsOf("destroyed")),
      ElementsAre("lifetime@73:62", "lifetime@73:62#1=unchecked-annotation"));
  EXPECT_THAT(lifetimes(obligationsOf("others")),
              ElementsAre("lifetime@75:83", "lifetime@75:88",
                          "lifetime@75:83#1=unchecked-annotation"));
  EXPECT_FALSE(summaryOf(declNamed("others"))->Definition->LifetimeVouched);
  EXPECT_THAT(lifetimes(obligationsOf("released")),
              ElementsAre("lifetime@77:55", "lifetime@77:55#1"));
  EXPECT_THAT(lifetimes(obligationsOf("dangling")),
              ElementsAre("lifetime@78:37"));
}

/// Owners and views the analysis recognizes, for the dangling borrows below.
constexpr const char *DanglingMocks = R"cpp(
namespace std {
template <class T> struct remove_reference { using type = T; };
template <class T> struct remove_reference<T &> { using type = T; };
template <class T> typename remove_reference<T>::type &&move(T &&t) noexcept;
template <class C> struct basic_string_view {
  basic_string_view();
  unsigned long size() const;
};
using string_view = basic_string_view<char>;
template <class C> struct basic_string {
  basic_string();
  basic_string(basic_string &&);
  basic_string(basic_string_view<C>);
  ~basic_string();
  operator basic_string_view<C>() const;
};
using string = basic_string<char>;
template <class F> struct function {
  template <class G> function &operator=(G) { return *this; }
  ~function();
};
}
)cpp";

TEST_F(UnsafetyScoreExtractorTest, DanglingBorrowsAreCharged) {
  // What the analysis reports in functions that dereference nothing and pass
  // no pointer: stores of a borrow of a local into a field or a global, and
  // uses of a view out of scope, by a call or a construction.
  extract(std::string(DanglingMocks) + R"cpp(
struct S {
  std::string_view v, a;
  std::function<int()> cb;
  void set();
  void callback();
};
std::string_view gv;
void S::set() { std::string t; v = t; }
void g(S &s) { std::string t; s.a = t; }
void S::callback() { int x = 0; cb = [&x] { return x; }; }
void construct() { std::string_view v; { std::string s; v = s; } std::string t(v); }
void called() { std::string_view v; { std::string s; v = s; } (void)v.size(); }
void global() { std::string t; gv = t; }
)cpp");
  // At the borrow stored, or the use.
  EXPECT_THAT(lifetimes(obligationsOf("set")), ElementsAre("lifetime@32:36"));
  // The analysis only sees the fields of `this` dangle.
  EXPECT_THAT(lifetimes(obligationsOf("g")), IsEmpty());
  EXPECT_THAT(lifetimes(obligationsOf("callback")),
              ElementsAre("lifetime@34:40"));
  EXPECT_THAT(lifetimes(obligationsOf("construct")),
              ElementsAre("lifetime@35:80"));
  EXPECT_THAT(lifetimes(obligationsOf("called")),
              ElementsAre("lifetime@36:69"));
  EXPECT_THAT(lifetimes(obligationsOf("global")),
              ElementsAre("lifetime@37:37"));
  for (StringRef Fn : {"set", "callback", "construct", "called", "global"})
    EXPECT_THAT(reportedOf(Fn), ElementsAre(testing::StartsWith("dangling@")))
        << Fn.str();
}

TEST_F(UnsafetyScoreExtractorTest, DanglingUsesAreChargedOnce) {
  extract(R"cpp(
int three(bool c) {
  int *p;
  { int x = 0, y = 0, z = 0; p = c ? &x : (c ? &y : &z); }
  return *p;
}
)cpp");
  // Three borrows are reported at the one use: one more obligation, on top
  // of the dereference.
  EXPECT_THAT(lifetimes(obligationsOf("three")),
              ElementsAre("lifetime@5:10", "lifetime@5:10#1"));
}

TEST_F(UnsafetyScoreExtractorTest, SuspectedDanglingUsesAreNotCharged) {
  extract(std::string(DanglingMocks) + R"cpp(
void moved() {
  std::string_view v;
  { std::string s; v = s; std::string u = std::move(s); }
  (void)v.size();
}
int *gp;
int main() { int x = 0; gp = &x; return 0; }
)cpp");
  // A borrow of what may have been moved ("could be a false positive"), and
  // a local of `main` stored into a global, which dangles after `main`
  // returns.
  EXPECT_THAT(lifetimes(obligationsOf("moved")), IsEmpty());
  EXPECT_THAT(lifetimes(obligationsOf("main")), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, BorrowsAreCredited) {
  extract(std::string(InvalidationMocks) + R"cpp(
struct Obj { WTF::Vector<int> &vector(); WTF::Plain &plain(); WTF::PrivateVector<int> &buffer(); };
int local(Obj *o) { Borrow v = o->vector(); use(v->span()); int *p = v->data(); return *p; }
int temporary(Obj *o) { use(borrow(o->vector())->span()); return *borrow(o->vector())->data(); }
int plain(Obj *o) { Borrow v = o->plain(); use(v->span()); int *p = v->data(); return *p; }
int unborrowed(Obj *o) { WTF::Vector<int> &v = o->vector(); int *p = v.data(); return *p; }
int invalidated(Obj *o) {
  std::vector<int> w; int *q = w.data(); w.push_back(1);
  Borrow v = o->vector(); int *p = v->data(); return *p + *q;
}
int indexed(Obj *o) { int s = borrow(o->vector())[0]; for (int i : borrow(o->vector())) s += i; return s; }
int privateBases(Obj *o) { Borrow v = o->buffer(); return *v->data(); }
int freed(Obj *o) { Borrow b(o->vector()); int *p = b->data(); free(p); return *p; }
int ended(Obj *o) { Borrow b(o->vector()); int *p = b->data(); b.~Borrow(); return *p; }
)cpp",
          LifetimeSafetyArgs);
  // What only borrows a live Borrow of a class implementing CanBorrow (a
  // local or a temporary) is trapped, as is an argument, whatever the
  // callee. (`o->` is exported.)
  EXPECT_THAT(lifetimes(obligationsOf("local")),
              ElementsAre("lifetime@72:33=exported:0",
                          "lifetime@72:50=webkit-borrow",
                          "lifetime@72:71=webkit-borrow",
                          "lifetime@72:88=webkit-borrow"));
  EXPECT_THAT(callsOf("local"),
              testing::Contains("direct:use@72:45 0:live:borrow,opaque=0"));
  EXPECT_THAT(
      lifetimes(obligationsOf("temporary")),
      ElementsAre("lifetime@73:48=webkit-borrow", "lifetime@73:37=exported:0",
                  "lifetime@73:66=webkit-borrow",
                  "lifetime@73:86=webkit-borrow", "lifetime@73:75=exported:0"));
  EXPECT_THAT(callsOf("temporary"),
              testing::Contains("direct:use@73:25 0:live:borrow,opaque=0"));
  // Not a Borrow of a class without the protocol (Borrow would not compile
  // with it), nor what a reference to the container borrows.
  for (const char *Name : {"plain", "unborrowed"})
    for (const std::string &O : lifetimes(obligationsOf(Name)))
      EXPECT_THAT(O, testing::Not(testing::HasSubstr("webkit-borrow"))) << Name;
  // A report of an invalidation withdraws what a Borrow credits, as any
  // credit of the function.
  EXPECT_THAT(lifetimes(obligationsOf("invalidated")),
              ElementsAre("lifetime@78:15=exported:0",
                          "lifetime@78:37=opaque:0", "lifetime@78:54=opaque:0",
                          "lifetime@78:59", "lifetime@78:59#1"));
  // Indexing a Borrow, or iterating over it, accesses the elements of what
  // it borrows, as indexing a container does, which costs nothing.
  EXPECT_THAT(
      lifetimes(obligationsOf("indexed")),
      ElementsAre("lifetime@80:39=exported:0", "lifetime@80:76=exported:0"));
  // WTF::Vector implements CanBorrow through private bases.
  EXPECT_THAT(lifetimes(obligationsOf("privateBases")),
              ElementsAre("lifetime@81:40=exported:0",
                          "lifetime@81:59=webkit-borrow",
                          "lifetime@81:61=webkit-borrow"));
  // What the analysis reports invalidated (freed, or the Borrow ended) is not
  // credited.
  EXPECT_THAT(lifetimes(obligationsOf("freed")),
              ElementsAre("lifetime@82:31=exported:0",
                          "lifetime@82:54=opaque:0", "lifetime@82:80=opaque:0",
                          "lifetime@82:80#1"));
  EXPECT_THAT(lifetimes(obligationsOf("ended")),
              ElementsAre("lifetime@83:31=exported:0",
                          "lifetime@83:54=opaque:0", "lifetime@83:84=opaque:0",
                          "lifetime@83:84#1"));
}

TEST_F(UnsafetyScoreExtractorTest, BorrowsDoNotNeedTheWarnings) {
  // A Borrow is checked at run time: no warning need be enabled.
  extract(std::string(InvalidationMocks) + R"cpp(
struct Obj { WTF::Vector<int> &vector(); };
int local(Obj *o) { Borrow v = o->vector(); int *p = v->data(); return *p; }
)cpp");
  EXPECT_THAT(lifetimes(obligationsOf("local")),
              ElementsAre("lifetime@72:33=exported:0",
                          "lifetime@72:55=webkit-borrow",
                          "lifetime@72:72=webkit-borrow"));
}

/// \returns \p Obligations without their locations, e.g. "null" or
/// "lifetime?if:webkit-ref-counted".
std::vector<std::string>
withoutLocations(const std::vector<std::string> &Obligations) {
  std::vector<std::string> Result;
  for (StringRef O : Obligations) {
    auto [Category, Rest] = O.split('@');
    Result.push_back((Category + Rest.drop_until([](char C) {
                       return C == '?' || C == '=';
                     })).str());
  }
  return Result;
}

/// Mocks of WebKit's smart pointers and of classes using them, as the WebKit
/// checkers recognize them.
constexpr const char *WebKitMocks = R"cpp(
template <typename T> struct RefPtr {
  RefPtr(T *p);
  ~RefPtr();
  T *get() const { return t; }
  T *t;
};
template <typename T> struct CheckedPtr {
  CheckedPtr(T *p);
  ~CheckedPtr();
  T *get() const { return t; }
  T *t;
};
struct RefCounted {
  void ref() const;
  void deref() const;
};
struct CanMakeCheckedPtr {
  void incrementCheckedPtrCount() const;
  void decrementCheckedPtrCount() const;
};
struct Node : RefCounted {
  int x;
  void update();
  void take(int);
  int trivial() const { return x; }
};
struct Checked : CanMakeCheckedPtr {
  int x;
  void update();
};
struct Plain {
  int x;
  void update();
};
void sideEffect();
int sideEffectInt();
int clear(RefPtr<Node> &);
Node *getNode();
Checked *getChecked();
)cpp";

TEST_F(UnsafetyScoreExtractorTest, WebKitTemporaries) {
  extract(std::string(WebKitMocks) + R"cpp(
void call() { RefPtr<Node>(getNode()).get()->update(); }
int field() { return RefPtr<Node>(getNode()).get()->x + sideEffectInt(); }
)cpp");
  // A temporary smart pointer lives until the end of the full-expression.
  EXPECT_THAT(withoutLocations(obligationsOf("call")),
              ElementsAre("null", "lifetime?if:webkit-ref-counted"));
  EXPECT_THAT(
      withoutLocations(obligationsOf("field")),
      ElementsAre("overflow", "null", "lifetime?if:webkit-ref-counted"));
}

TEST_F(UnsafetyScoreExtractorTest, WebKitReportedCalls) {
  extract(std::string(WebKitMocks) + R"cpp(
struct Holder {
  Node *raw;
  int field() { sideEffect(); return raw->x; }
  void call() { raw->update(); }
  int trivialCall() { sideEffect(); return raw->trivial(); }
};
void returnedCall() { getNode()->update(); }
void derefCall() { (*getNode()).update(); }
void parameterCall(Node *n) { n->update(); }
)cpp");
  // The CallArgs checker reports calling a non-trivial member function on an
  // unprotected object, at the call.
  EXPECT_THAT(withoutLocations(obligationsOf("call")),
              ElementsAre("null", "lifetime?if:webkit-ref-counted"));
  EXPECT_THAT(withoutLocations(obligationsOf("returnedCall")),
              ElementsAre("null", "lifetime?if:webkit-ref-counted"));
  EXPECT_THAT(withoutLocations(obligationsOf("derefCall")),
              ElementsAre("null", "lifetime?if:webkit-ref-counted"));
  // It does not report a field access or a trivial member function: they are
  // charged instead.
  EXPECT_THAT(withoutLocations(obligationsOf("field")),
              ElementsAre("null", "lifetime"));
  EXPECT_THAT(withoutLocations(obligationsOf("trivialCall")),
              ElementsAre("null", "lifetime"));
  // It accepts a parameter because it checks the callers' arguments: the
  // obligation is exported to them.
  EXPECT_THAT(withoutLocations(obligationsOf("parameterCall")),
              ElementsAre("null", "lifetime=exported:0"));
}

TEST_F(UnsafetyScoreExtractorTest, WebKitFamilies) {
  extract(std::string(WebKitMocks) + R"cpp(
Plain *getPlain();
void plain() { getPlain()->update(); }
void checkedLocal() {
  CheckedPtr<Checked> c = getChecked();
  c.get()->update();
}
void checkedReported() { getChecked()->update(); }
)cpp");
  EXPECT_THAT(withoutLocations(obligationsOf("plain")),
              ElementsAre("null", "lifetime"));
  EXPECT_THAT(withoutLocations(obligationsOf("checkedLocal")),
              ElementsAre("null", "lifetime?if:webkit-checked"));
  EXPECT_THAT(withoutLocations(obligationsOf("checkedReported")),
              ElementsAre("null", "lifetime?if:webkit-checked"));
}

TEST_F(UnsafetyScoreExtractorTest, WebKitIndexingAndArithmetic) {
  extract(std::string(WebKitMocks) + R"cpp(
int arithmetic() {
  RefPtr<Node> p = getNode();
  return (p.get() + 1)->x;
}
int subscript() {
  RefPtr<Node> p = getNode();
  return p.get()[0].x;
}
)cpp");
  // Pointer arithmetic and indexing reach another object.
  EXPECT_THAT(withoutLocations(obligationsOf("arithmetic")),
              ElementsAre("null", "lifetime", "bounds"));
  EXPECT_THAT(withoutLocations(obligationsOf("subscript")),
              ElementsAre("bounds", "null", "lifetime"));
}

TEST_F(UnsafetyScoreExtractorTest, WebKitTemplatesAndNullObligations) {
  extract(std::string(WebKitMocks) + R"cpp(
template <typename T> void pattern() {
  RefPtr<T> p = getNode();
  p.get()->update();
}
void instantiate() { pattern<Node>(); }
int nulls() {
  RefPtr<Node> protector = getNode();
  {
    Node *n = protector.get();
    if (!n)
      return 0;
    return n->x;
  }
}
)cpp");
  // The instantiation is checked; the pattern is not.
  using namespace ast_matchers;
  auto Matches = match(
      functionDecl(hasName("pattern"), isTemplateInstantiation()).bind("f"),
      AST->getASTContext());
  ASSERT_EQ(Matches.size(), 1u);
  EXPECT_THAT(
      withoutLocations(obligationsOf(Matches[0].getNodeAs<NamedDecl>("f"))),
      ElementsAre("null", "lifetime?if:webkit-ref-counted"));
  // Protected pointers may be null: the Null obligation is decided by other
  // means only.
  EXPECT_THAT(
      withoutLocations(obligationsOf("nulls")),
      ElementsAre("null=known-non-null", "lifetime?if:webkit-ref-counted"));
}

TEST_F(UnsafetyScoreExtractorTest, ConditionalVerdicts) {
  // Kept in the order of the mechanisms (the report applies them, see
  // UnsafetyScoreReportTest).
  Obligation O{ObligationCategory::Lifetime, 0, 1, 1};
  addConditionalVerdict(O.Conditional, Mechanism::WebKitChecked);
  addConditionalVerdict(O.Conditional, Mechanism::WebKitRefCounted);
  EXPECT_THAT(O.Conditional,
              ElementsAre(ConditionalVerdict{Mechanism::WebKitRefCounted},
                          ConditionalVerdict{Mechanism::WebKitChecked}));
  EXPECT_EQ(O.getVerdict(), Verdict::Unsafe);
  EXPECT_TRUE(isConditional(Mechanism::WebKitRefCounted));
  EXPECT_FALSE(isConditional(Mechanism::LifetimeSafety));
  EXPECT_EQ(getVerdict(Mechanism::WebKitRefCounted), Verdict::Discharged);
  EXPECT_EQ(getVerdict(Mechanism::WebKitChecked), Verdict::Trapped);
}

TEST_F(UnsafetyScoreExtractorTest, ExportedToCallers) {
  extract(R"cpp(
int &deref(int *p) { return *p; }
int use(int *q, int *r) {
  int x = 0;
  if (r)
    return deref(&x) + deref(q) + deref(r);
  return deref(nullptr);
}
)cpp",
          LifetimeSafetyArgs);
  // Outlining `*p` into a helper does not hide it: the helper exports the
  // lifetime of what it dereferences to its callers, which decide it for
  // what they pass, or forward it. Whether `p` is null the helper can check
  // itself: that is charged once, in its body.
  EXPECT_THAT(obligationsOf("deref"),
              ElementsAre("null@2:29", "lifetime@2:29=exported:0"));
  EXPECT_THAT(obligationsOf("use"),
              UnorderedElementsAre("overflow@6:22", "overflow@6:33"));
  EXPECT_THAT(callsOf("use"), ElementsAre("direct:deref@6:12 0:live",
                                          "direct:deref@6:24 0:forwards=0",
                                          "direct:deref@6:35 0:forwards=1",
                                          "direct:deref@7:10 0:live:static"));
}

TEST_F(UnsafetyScoreExtractorTest, CastsOfParametersAreExported) {
  extract(R"cpp(
struct B { virtual ~B(); };
struct D : B {};
template <class X> X *as(void *p) { return static_cast<X *>(p); }
D &down(B &b) { return static_cast<D &>(b); }
long *wide(unsigned long v) { return (long *)v; }
int *narrow(int i) { return (int *)(long)i; }
D *local() { B b; return static_cast<D *>(&b); }
int *captured(void *p) { return [p] { return static_cast<int *>(p); }(); }
bool use(void *v) { return as<int>(v) == as<int>(v); }
)cpp");
  // Only the callers know what type the object they pass has: `as<int>`
  // called twice costs two casts, as the casts written inline would.
  EXPECT_THAT(obligationsOf("as"), ElementsAre("cast@4:44=exported:0"));
  EXPECT_THAT(callsOf("use"), ElementsAre("direct:as@10:28 0:forwards=0",
                                          "direct:as@10:42 0:forwards=0"));
  // A reference is never rebound: the object it designates is the caller's.
  EXPECT_THAT(obligationsOf("down"), ElementsAre("cast@5:24=exported:0"));
  // An integer as wide as a pointer may be one; a narrower one is not
  // something a caller can make a valid pointer. What the call knows about
  // an address does not decide what is passed by value.
  EXPECT_THAT(obligationsOf("wide"), ElementsAre("cast@6:38=opaque:0"));
  EXPECT_THAT(obligationsOf("narrow"), ElementsAre("cast@7:29"));
  EXPECT_THAT(callsOf("narrow"), IsEmpty());
  // The analysis reports the address of a local returned.
  EXPECT_THAT(obligationsOf("local"),
              ElementsAre("cast@8:26", "lifetime@8:26"));
  // The captures of a lambda are the fields of its closure object: a cast
  // of one is charged once in its body, as a cast of a field is in a method.
  EXPECT_THAT(obligationsOf("operator()"), ElementsAre("cast@9:46"));
}

TEST_F(UnsafetyScoreExtractorTest, NullChecksAreChargedInTheBody) {
  extract(R"cpp(
int deref(int *p) { return *p; }
int twice(int *p, int *q) { return deref(p) + deref(q); }
)cpp");
  // One check in `deref` would fix both calls: one Null obligation, while
  // the lifetime of what each call passes is the caller's.
  EXPECT_THAT(obligationsOf("deref"),
              ElementsAre("null@2:28", "lifetime@2:28=exported:0"));
  EXPECT_THAT(obligationsOf("twice"), ElementsAre("overflow@3:45"));
}

TEST_F(UnsafetyScoreExtractorTest, UnionMembers) {
  extract(R"cpp(
void sink(int);
union U { int i; unsigned u; struct S { int a; } s; int arr[2]; };
struct Tagged { int kind; union { int i; long l; }; };
void locals() {
  U x;
  x.i = 1;
  x.s.a = 2;
  x.arr[0] = 3;
  sink(x.i);
  sink(x.u);
  int &r = x.i;
  x.u += 1;
  Tagged t;
  t.l = 4;
  sink(t.i);
}
int byPointer(U *p) { p->i = 1; return p->i; }
int byReference(U &r) { return r.i; }
int byValue(U u) { return u.i; }
int anonymous(Tagged t) { return t.i; }
union V { int i; long l; int get() { return i; } };
)cpp");
  // Storing to a member (or a part of it) makes it active; any other access
  // may read an inactive member: reading it, binding a reference to it, or a
  // compound assignment. A member of an anonymous union is a union member.
  EXPECT_THAT(obligationsOf("locals"),
              UnorderedElementsAre("bounds@9:10=constant-index", "union@10:10",
                                   "union@11:10", "union@12:14", "union@13:5",
                                   "union@16:10"));
  // Which member of a union the caller passes is active is up to it.
  EXPECT_THAT(obligationsOf("byPointer"),
              UnorderedElementsAre("null@18:24", "lifetime@18:24=exported:0",
                                   "null@18:41=known-non-null",
                                   "lifetime@18:41=exported:0",
                                   "union@18:43=exported:0"));
  EXPECT_THAT(obligationsOf("byReference"),
              ElementsAre("union@19:34=exported:0"));
  EXPECT_THAT(obligationsOf("byValue"), ElementsAre("union@20:29=opaque:0"));
  EXPECT_THAT(obligationsOf("anonymous"), ElementsAre("union@21:36=opaque:0"));
  // Which member of the union a member function is called on is active is
  // charged once in the member function: no caller decides it, and each
  // would pay it.
  EXPECT_THAT(obligationsOf("get"), ElementsAre("union@22:45"));
}

TEST_F(UnsafetyScoreExtractorTest, UnionMembersAreReadByAnyAccess) {
  extract(R"cpp(
void *operator new(unsigned long, void *p) noexcept;
struct T { int a; int b; };
struct Str { Str(); Str(const Str &); ~Str(); unsigned size() const; };
union W { int i; float f; T t; Str s; int arr[2]; W() {} ~W() {} };
W g;
int helperRead(const int &r);
void stores(T t) { g.t = t; g.i = 1; g.t.a = 2; g.arr[1] = 3; }
T copy() { T t = g.t; return t; }
void assign(T &t) { t = g.t; }
int binding() { auto [x, y] = g.t; return x; }
int reference() { const T &r = g.t; return r.a; }
int *address() { return &g.i; }
void increment() { g.i++; }
unsigned method() { return g.s.size(); }
Str returned() { return g.s; }
int bitCast() { return __builtin_bit_cast(int, g.f); }
int helper() { return helperRead(g.i); }
void construct() { new (&g.s) Str(); }
)cpp");
  auto UnionsOf = [&](StringRef Name) {
    std::vector<std::string> Unions;
    for (std::string &O : obligationsOf(Name))
      if (StringRef(O).starts_with("union@"))
        Unions.push_back(O);
    return Unions;
  };
  // A built-in or trivial assignment stores to a member (or a part of it).
  EXPECT_THAT(UnionsOf("stores"), IsEmpty());
  // Copying a member of class type (a trivial copy), binding a reference to
  // it, taking its address and calling its member functions read it, as
  // does constructing an object in its storage.
  for (StringRef Name :
       {"copy", "assign", "binding", "reference", "address", "increment",
        "method", "returned", "bitCast", "helper", "construct"})
    EXPECT_THAT(UnionsOf(Name), testing::SizeIs(1)) << Name;
}

TEST_F(UnsafetyScoreExtractorTest, PointerToMemberOfUnion) {
  extract(R"cpp(
union U { int i; float f; };
int read(U &u, int U::*m) { return u.*m; }
int readThrough(U *u, int U::*m) { return u->*m; }
void write(U &u, int U::*m) { u.*m = 1; }
)cpp");
  // Which member a member pointer names is not known: reading through it
  // may read an inactive member; assigning through it costs nothing.
  EXPECT_THAT(obligationsOf("read"),
              UnorderedElementsAre("null@3:37", "union@3:37=exported:0"));
  EXPECT_THAT(obligationsOf("readThrough"),
              UnorderedElementsAre("null@4:44", "lifetime@4:44=exported:0",
                                   "null@4:44#1", "union@4:44=exported:0"));
  EXPECT_THAT(obligationsOf("write"), ElementsAre("null@5:32"));
}

TEST_F(UnsafetyScoreExtractorTest, ObligationsAboutThis) {
  extract(R"cpp(
struct V {
  int tag;
  union { int i; float f; };
  float asF() const { return f; }
  float twice() const { return asF() + this->asF(); }
  V() : tag(0) { tag = i; }
  ~V() { tag = i; (void)asF(); }
  void lambda() { [this] { tag = i; }(); }
};
struct Base { int get(); int twice(); ~Base(); };
struct Impl : Base { int x; };
int Base::get() { return static_cast<Impl *>(this)->x; }
int Base::twice() { return get() + this->get(); }
Base::~Base() { (void)get(); }
struct Derived : Impl { Derived() { (void)get(); } };
int call(Impl &i, Impl *p) { Impl local; return i.get() + p->get() + local.get(); }
struct Leaf;
struct Crtp { Leaf &ref(); const Leaf *ptr() const; Leaf *cStyle(); };
struct Leaf : Crtp { int y; };
Leaf &Crtp::ref() { return static_cast<Leaf &>(*this); }
const Leaf *Crtp::ptr() const { return static_cast<const Leaf *>((this)); }
Leaf *Crtp::cStyle() { return (Leaf *)this; }
struct Holder {
  void *p; long n; Base *b;
  int *field() { return static_cast<int *>(this->p); }
  int *fromInt() { return (int *)n; }
  Impl *member() { return static_cast<Impl *>(b); }
  long *self() { return reinterpret_cast<long *>(this); }
};
)cpp");
  // Which member of a union in the object a method is called on is active
  // is charged once in the method: no caller decides it, and each would pay
  // it again. The calls forwarding `this` carry nothing then.
  EXPECT_THAT(obligationsOf("asF"), ElementsAre("union@5:30"));
  EXPECT_THAT(callsOf("V::twice"), IsEmpty());
  EXPECT_THAT(obligationsOf("V::V"), ElementsAre("union@7:24"));
  EXPECT_THAT(obligationsOf("~V"), ElementsAre("union@8:16"));
  // In a lambda, `this` is a capture, which is charged as a field of the
  // closure object: once, in its body.
  EXPECT_THAT(obligationsOf("operator()"), ElementsAre("union@9:34"));
  // What type the object really has is up to the code naming it: a downcast
  // of `this` itself is exported. The lifetime of `this` is charged where
  // the call names the object.
  EXPECT_THAT(obligationsOf("get"), ElementsAre("null@13:51", "lifetime@13:51",
                                                "cast@13:26=exported:this"));
  EXPECT_THAT(callsOf("Base::twice"),
              ElementsAre("direct:Base::get@14:28 this:forwards=this",
                          "direct:Base::get@14:42 this:forwards=this"));
  EXPECT_THAT(callsOf("Derived::Derived"),
              ElementsAre("direct:Base::get@16:43 this:forwards=this"));
  // A destructor is called where no call shows it: its calls do not forward
  // its object.
  EXPECT_THAT(callsOf("~Base"), ElementsAre("direct:Base::get@15:23"));
  EXPECT_THAT(callsOf("call"),
              ElementsAre("direct:Base::get@17:51 this:forwards=0",
                          "direct:Base::get@17:62 this:forwards=1",
                          "direct:Base::get@17:76"));
  // So is it in a CRTP base, whatever the cast is spelled like.
  EXPECT_THAT(obligationsOf("ref"), ElementsAre("cast@21:28=exported:this"));
  EXPECT_THAT(obligationsOf("ptr"), ElementsAre("cast@22:40=exported:this"));
  EXPECT_THAT(obligationsOf("cStyle"), ElementsAre("cast@23:31=exported:this"));
  // Casting what is reached through `this`, or `this` to an unrelated type,
  // is charged once in the method.
  EXPECT_THAT(obligationsOf("field"), ElementsAre("cast@26:25"));
  EXPECT_THAT(obligationsOf("fromInt"), ElementsAre("cast@27:27"));
  EXPECT_THAT(obligationsOf("member"), ElementsAre("cast@28:27"));
  EXPECT_THAT(obligationsOf("self"), ElementsAre("cast@29:25"));
}

TEST_F(UnsafetyScoreExtractorTest, DowncastOfThisByOrigin) {
  extract(R"cpp(
struct Leaf;
struct Crtp {
  Crtp *m; Crtp &r;
  Leaf &viaRef(); Leaf *viaPtr(); Leaf *viaAddr();
  Leaf *viaField(); Leaf &viaRefField(); Leaf &viaOther(Crtp &o);
};
struct Leaf : Crtp { int y; };
Leaf &Crtp::viaRef() { Crtp &self = *this; return static_cast<Leaf &>(self); }
Leaf *Crtp::viaPtr() { Crtp *p = this; return static_cast<Leaf *>(p); }
Leaf *Crtp::viaAddr() { return static_cast<Leaf *>(&*this); }
Leaf *Crtp::viaField() { return static_cast<Leaf *>(m); }
Leaf &Crtp::viaRefField() { return static_cast<Leaf &>(r); }
Leaf &Crtp::viaOther(Crtp &o) { Crtp &x = o; return static_cast<Leaf &>(x); }
)cpp");
  // Whether a downcast is of `this` itself is decided by what the operand
  // is: a copy of `this`, a reference bound to `*this`, `&*this`.
  EXPECT_THAT(obligationsOf("viaRef"), ElementsAre("cast@9:51=exported:this"));
  EXPECT_THAT(obligationsOf("viaPtr"), ElementsAre("cast@10:47=exported:this"));
  EXPECT_THAT(obligationsOf("viaAddr"),
              ElementsAre("cast@11:32=exported:this"));
  // A field (a pointer or a reference) is read from the object: charged once
  // in the method.
  EXPECT_THAT(obligationsOf("viaField"), ElementsAre("cast@12:33"));
  EXPECT_THAT(obligationsOf("viaRefField"), ElementsAre("cast@13:36"));
  // A reference bound to a parameter is that parameter's.
  EXPECT_THAT(obligationsOf("viaOther"), ElementsAre("cast@14:53=exported:0"));
}

TEST_F(UnsafetyScoreExtractorTest, ArgumentsPassedOnForward) {
  extract(R"cpp(
union U { int i; float f; };
struct B { virtual ~B(); };
struct D : B { int x; };
using F = void (*)(int);
float getU(U &u) { return u.f; }
float byValue(U u) { return u.f; }
D &as(B &b) { return static_cast<D &>(b); }
F asF(void (*g)()) { return reinterpret_cast<F>(g); }
long *fromInt(long n) { return (long *)n; }
float wrapU(U &u) { return getU(u); }
float wrapValue(U u) { return byValue(u); }
int wrapB(B &b) { return as(b).x; }
void wrapF(void (*g)()) { asF(g)(1); }
long wrapInt(long n) { return *fromInt(n); }
)cpp");
  // Whatever may carry an exported obligation forwards it: a reference, a
  // union passed by value, a function pointer, an integer.
  EXPECT_THAT(callsOf("wrapU"), ElementsAre("direct:getU@11:28 0:forwards=0"));
  EXPECT_THAT(callsOf("wrapValue"),
              ElementsAre("direct:byValue@12:31 0:forwards=0"));
  EXPECT_THAT(callsOf("wrapB"), ElementsAre("direct:as@13:26 0:forwards=0"));
  EXPECT_THAT(callsOf("wrapF"),
              ElementsAre("indirect@14:27", "direct:asF@14:27#1 0:forwards=0"));
  EXPECT_THAT(callsOf("wrapInt"),
              ElementsAre("direct:fromInt@15:32 0:forwards=0"));
}

TEST_F(UnsafetyScoreExtractorTest, TemplateArgumentsAreUsedBySpecializations) {
  extract(R"cpp(
template <void (*F)(int *)> void call(int *p) { F(p); }
template <void (*F)(int *)> struct Attr {
  static void set(int *p) { F(p); }
};
template <void (*F)(int *)> using Alias = Attr<F>;
template <void (*F)(int *)> void callLambda(int *p) { F(p); }
void setter(int *p) { *p = 1; }
void other(int *p) { *p = 2; }
void use(int *p) {
  call<setter>(p);
  call<&other>(p);
  Attr<setter>::set(p);
  Alias<other>::set(p);
  callLambda<+[](int *q) { *q = 3; }>(p);
}
)cpp");
  // The specializations call them: a call the specializations record, not
  // an address taken. (An alias template is not looked through.)
  EXPECT_THAT(addressTakenOf("use"), UnorderedElementsAre("other"));
  // The lambda's static invoker stands for its call operator.
  EXPECT_THAT(callsOf("callLambda"),
              ElementsAre("direct:use(int *)::(lambda)::operator()@7:55 "
                          "0:forwards=0"));
}

TEST_F(UnsafetyScoreExtractorTest, TemplateArgumentsInTypesAndUndefined) {
  extract(R"cpp(
# 1 "sys.h" 3
template <void (*F)(void *)> struct SysBox { static void run(void *p) { F(p); } };
template <class T> struct SysWrap { static void run(void *p) { T::run(p); } };
# 5 "input.cc" 2
template <class T> struct Outer { static void run(void *p) { T::run(p); } };
template <void (*F)(void *)> struct Ext { static void run(void *p) { F(p); } };
void inner(void *p) { (void)static_cast<int *>(p); }
void wrapped(void *p) { (void)static_cast<int *>(p); }
void undefined(void *p) { (void)static_cast<int *>(p); }
extern template struct Ext<&undefined>;
void use(void *p) {
  Outer<SysBox<&inner>>::run(p);
  SysWrap<SysBox<&wrapped>>::run(p);
  Ext<&undefined>::run(p);
}
)cpp");
  // What a system template is given in a type argument may be called
  // anywhere, as may what a template instantiated elsewhere is given.
  EXPECT_THAT(addressTakenOf("use"),
              UnorderedElementsAre("inner", "wrapped", "undefined"));
}

TEST_F(UnsafetyScoreExtractorTest, ImplicitCallsMayCallAnywhere) {
  extract(R"cpp(
struct C {
  int *p;
  int *begin() { return p; }
  int *end() { return p; }
};
struct M {
  M &operator=(const M &);
};
struct S { M m; };
int sum(C &c) {
  int s = 0;
  for (int x : c)
    s += x;
  return s;
}
void assign(S &a, const S &b) { a = b; }
)cpp");
  // The calls a range-based for makes are not recorded: what they call may
  // be called where no call shows it. What a defaulted assignment calls is
  // not looked into.
  EXPECT_THAT(addressTakenOf("sum"),
              UnorderedElementsAre("C::begin", "C::end"));
  EXPECT_THAT(addressTakenOf("assign"), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, UnionMembersInC) {
  AST = tooling::buildASTFromCodeWithArgs(R"c(
union P { long n; int *p; struct { _Bool b; } s; };
long asInt(union P *u) { return u->n; }
int *asPointer(union P *u) { return u->p; }
_Bool asBool(union P u) { return u.s.b; }
)c",
                                          {"-std=c11"}, "input.c");
  ASSERT_TRUE(AST);
  auto Extractor =
      makeTUSummaryExtractor(UnsafetyScoreEntitySummary::Name.str(), Builder);
  Extractor->HandleTranslationUnit(AST->getASTContext());
  // In C, reading another member than the last one stored reinterprets its
  // bytes: only a member that may have a trap representation is charged.
  EXPECT_THAT(obligationsOf("asInt"),
              ElementsAre("null@3:34", "lifetime@3:34=exported:0"));
  EXPECT_THAT(obligationsOf("asPointer"),
              UnorderedElementsAre("null@4:38", "lifetime@4:38=exported:0",
                                   "union@4:40=exported:0"));
  EXPECT_THAT(obligationsOf("asBool"), ElementsAre("union@5:36=opaque:0"));
}

TEST_F(UnsafetyScoreExtractorTest, WhatDependsOnParametersIsExported) {
  extract(R"cpp(
int *other();
void take(int **);
int checked(int *p) { return p ? *p : 0; }
int assigned(int *p) { p = other(); return *p; }
int incremented(int *p) { ++p; return *p; }
int escaped(int *p) { take(&p); return *p; }
int captured(int *p) { return [&] { return *p; }(); }
int local(int *p) { int *q = p; return *q; }
int member(int *p) { struct L { int *q; } l{p}; return *l.q; }
)cpp",
          LifetimeSafetyArgs);
  // What the function decides itself is not exported.
  EXPECT_THAT(
      obligationsOf("checked"),
      ElementsAre("null@4:34=known-non-null", "lifetime@4:34=exported:0"));
  // A parameter that may change to a value of the function's own: that is
  // charged in the body, and what the caller passes is exported as before.
  EXPECT_THAT(obligationsOf("assigned"),
              ElementsAre("null@5:44", "lifetime@5:44"));
  EXPECT_THAT(exportedForOf("assigned"), ElementsAre("0:lifetime"));
  // Arithmetic stays in the caller's buffer, or violates its bounds.
  EXPECT_THAT(obligationsOf("incremented"),
              ElementsAre("bounds@6:27=exported:0", "null@6:39",
                          "lifetime@6:39=exported:0"));
  // One whose address is taken may be changed through it to anything.
  EXPECT_THAT(obligationsOf("escaped"),
              ElementsAre("null@7:40", "lifetime@7:40"));
  // A capture is provided by whoever calls the lambda.
  EXPECT_THAT(obligationsOf("operator()"),
              ElementsAre("null@8:44", "lifetime@8:44=opaque:this"));
  // Copies are followed; an aggregate holding the pointer is not.
  EXPECT_THAT(obligationsOf("local"),
              ElementsAre("null@9:40", "lifetime@9:40=exported:0"));
  EXPECT_THAT(obligationsOf("member"),
              ElementsAre("null@10:56", "lifetime@10:56=opaque:0"));
}

TEST_F(UnsafetyScoreExtractorTest, DiscardingAVariableReadsIt) {
  extract(R"cpp(
#define UNUSED_PARAM(variable) (void)variable
struct C { int a, b; };
void use(int);
void sink(C *);
void voided(C *cell) {
  C *t = cell;
  (void)t;
  use(t->a);
  use(t->b);
}
void unused(C *p) { UNUSED_PARAM(p); sink(p); }
void address(C *p) { (void)&p; sink(p); }
)cpp");
  // `(void)t` changes nothing: what is known of `t` stays known.
  EXPECT_THAT(nullObligations(obligationsOf("voided")),
              UnorderedElementsAre("null@9:8", "null@10:8=known-non-null"));
  // Nor does it change what a parameter passed on is.
  EXPECT_THAT(callsOf("unused"), ElementsAre("direct:sink@12:38 0:forwards=0"));
  // Taking its address, even to discard it, may.
  EXPECT_THAT(callsOf("address"),
              ElementsAre("direct:sink@13:32 0:local:opaque=0"));
}

TEST_F(UnsafetyScoreExtractorTest, ReadingAReferenceCaptureKeepsTheOrigin) {
  extract(R"cpp(
int *other();
void sink(int *);
void take(int **);
void reads(int *p) { auto l = [&] { return *p; }; l(); sink(p); }
void writes(int *p) { auto l = [&] { p = other(); }; l(); sink(p); }
void increments(int *p) { auto l = [&] { ++p; }; l(); sink(p); }
void addresses(int *p) { auto l = [&] { take(&p); }; l(); sink(p); }
void reset(int *&);
void byReference(int *p) { auto l = [&] { reset(p); }; l(); sink(p); }
void bound(int *p) { auto l = [&] { int *&r = p; r = other(); }; l(); sink(p); }
void nested(int *p) { auto l = [&] { [&] { p = other(); }(); }; l(); sink(p); }
)cpp");
  // A lambda that only reads a pointer it captures by reference does not
  // change it: the call forwards it.
  EXPECT_THAT(callsOf("reads"),
              Contains(testing::HasSubstr("direct:sink@5:56 0:forwards=0")));
  // One that changes it (or may, through its address or a reference to it,
  // or in a lambda of its own) may whenever it is called.
  for (StringRef Name :
       {"writes", "increments", "addresses", "byReference", "bound", "nested"})
    EXPECT_THAT(callsOf(Name),
                Contains(testing::AllOf(
                    testing::HasSubstr("direct:sink"),
                    testing::Not(testing::HasSubstr("forwards=0")))))
        << Name.str();
}

TEST_F(UnsafetyScoreExtractorTest, RemovingConstToConvertToAnInteger) {
  extract(R"cpp(
typedef unsigned long uintptr_t;
uintptr_t encode(const int *cp) {
  return reinterpret_cast<uintptr_t>(const_cast<int *>(cp));
}
uintptr_t encodeC(const int *cp) { return (uintptr_t)(int *)cp; }
uintptr_t retyped(const int *cp) {
  return reinterpret_cast<uintptr_t>((long *)cp);
}
int *removed(const int *cp) { return const_cast<int *>(cp); }
)cpp");
  // Converting the pointer to an integer assumes nothing of what it points
  // to, whatever qualifiers it has.
  EXPECT_THAT(ofCategory(obligationsOf("encode"), "cast"), IsEmpty());
  EXPECT_THAT(ofCategory(obligationsOf("encodeC"), "cast"), IsEmpty());
  // A cast that also changes the type, or a pointer kept, is charged.
  EXPECT_THAT(ofCategory(obligationsOf("retyped"), "cast"),
              ElementsAre("cast@8:38=exported:0"));
  EXPECT_THAT(ofCategory(obligationsOf("removed"), "cast"),
              ElementsAre("cast@10:38=exported:0"));
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeBoundAccessorOfThisIsAPart) {
  extract(R"cpp(
void use(char *);
struct Builder {
  char *buf;
  char *data() [[clang::lifetimebound]];
  void extend() { use(data()); }
};
struct [[gsl::Pointer(char)]] View {
  char *data() const [[clang::lifetimebound]];
  void extend() const { use(data()); }
};
struct Base {
  virtual ~Base();
  Base *self() [[clang::lifetimebound]];
};
struct Derived : Base {};
void useDerived(Derived *);
struct Middle : Base {
  void down() { useDerived(static_cast<Derived *>(self())); }
};
)cpp");
  // What `data()` returns is storage of the object's own: only what `use`
  // stores in it is up to the callers.
  EXPECT_THAT(callsOf("Builder::extend"),
              Contains("direct:use@6:19 0:opaque=this"));
  // A view's value is what it views, the caller's.
  EXPECT_THAT(callsOf("View::extend"),
              Contains("direct:use@10:25 0:forwards=this"));
  // A pointer to the object's class is the whole object: its downcast is
  // the callers'.
  EXPECT_THAT(ofCategory(obligationsOf("Middle::down"), "cast"),
              ElementsAre("cast@19:28=exported:this"));
}

TEST_F(UnsafetyScoreExtractorTest, CastsASystemMacroSpells) {
  extract(R"cpp(
# 1 "sys.h" 3
struct S;
const void *make(const char *);
const void *id(const void *);
#define SYS_STR(s) ((const S *)make("" s ""))
#define SYS_CAST(x) ((const S *)(x))
#define SYS_ID_CAST(x) ((const S *)id(x))
# 9 "input.cc" 2
#define MY_STR(s) SYS_STR(s)
#define MY_CAST(x) ((const S *)id(x))
void sink(const S *);
void literal() { sink(SYS_STR("a")); }
void wrapped() { sink(MY_STR("a")); }
void given(const void *p) { sink(SYS_CAST(p)); }
void inside(const void *p) { sink(SYS_ID_CAST(p)); }
void mine() { sink(MY_CAST("a")); }
void number() { sink(SYS_CAST(4096)); }
)cpp");
  // A system macro that converts what it computes from literals is system
  // code, also through a macro of the user's.
  EXPECT_THAT(ofCategory(obligationsOf("literal"), "cast"), IsEmpty());
  EXPECT_THAT(ofCategory(obligationsOf("wrapped"), "cast"), IsEmpty());
  // What the user gives it, even in part, or a cast the user spells, is the
  // user's; so is a number the macro converts itself.
  EXPECT_THAT(ofCategory(obligationsOf("given"), "cast"), testing::SizeIs(1));
  EXPECT_THAT(ofCategory(obligationsOf("inside"), "cast"), testing::SizeIs(1));
  EXPECT_THAT(ofCategory(obligationsOf("mine"), "cast"), testing::SizeIs(1));
  EXPECT_THAT(ofCategory(obligationsOf("number"), "cast"), testing::SizeIs(1));
}

TEST_F(UnsafetyScoreExtractorTest, BoundsExported) {
  extract(R"cpp(
long bounds(int *p, int *q, int i) {
  int *a = p + i;
  int *b = i + p;
  int *c = p - 1;
  return p[i] + (a - q) + (b - c);
}
)cpp");
  // The extent of the buffer is up to the caller. A difference of pointers
  // is about two of them, and is charged in the body; so are the Bounds
  // obligations of p after the first.
  std::vector<std::string> Bounds;
  for (const std::string &O : obligationsOf("bounds"))
    if (StringRef(O).starts_with("bounds"))
      Bounds.push_back(O);
  EXPECT_THAT(Bounds, ElementsAre("bounds@3:14=exported:0", "bounds@4:14",
                                  "bounds@5:14", "bounds@6:13", "bounds@6:20",
                                  "bounds@6:30"));
}

TEST_F(UnsafetyScoreExtractorTest, UnsafeBufferUsageIsNoContract) {
  extract(R"cpp(
int *global;
[[clang::unsafe_buffer_usage]] int get(int *p, int i) {
  return p[i] + global[i];
}
int use(int *p) { return get(p, 1); }
struct C {
  [[clang::unsafe_buffer_usage]] C(int *p, int i) { p[i] = 0; }
};
void make(int *p) { C c(p, 1); }
)cpp");
  // The function is scored as any other, and its calls are charged what it
  // exports, as without the attribute: the Safe Buffers model does not
  // charge them one Bounds obligation more.
  EXPECT_THAT(obligationsOf("get"),
              UnorderedElementsAre("bounds@4:13=exported:0", "null@4:13",
                                   "lifetime@4:13=exported:0", "bounds@4:25",
                                   "null@4:25", "lifetime@4:25",
                                   "overflow@4:15"));
  EXPECT_THAT(obligationsOf("use"), IsEmpty());
  EXPECT_THAT(obligationsOf("make"), IsEmpty());
  EXPECT_THAT(callsOf("use"), ElementsAre("direct:get@6:26 0:forwards=0"));
  EXPECT_THAT(callsOf("make"), ElementsAre("direct:C::C@10:23 0:forwards=0"));
}

TEST_F(UnsafetyScoreExtractorTest, CallSiteArguments) {
  extract(R"cpp(
struct S {
  int m;
  void self();
};
void f(int *);
void g(S *, int &, int *, ...);
int *make();
void S::self() { g(this, m, &m); }
void args(int *p, int &r) {
  int arr[2];
  f(arr);
  f(&r);
  f(new int);
  f(make());
  f(p + 1);
  g(nullptr, r, p, p);
}
)cpp");
  // `this`, the address of an object, arrays and `new` are never null.
  // Variadic arguments are recorded only for a callee the translation unit
  // does not define, which any callee may stand for. `p + 1` forwards `p`, as
  // it is offset within the same buffer; `&r` and `r` forward the object `r`
  // designates, and `this` the object `self` is called on, `m` and `&m` a
  // part of it (which forwards only what the callee stores in it).
  // `make` exports nothing, so its call is not recorded.
  EXPECT_THAT(callsOf("self"), ElementsAre("direct:g@9:18 0:forwards=this "
                                           "1:opaque=this 2:opaque=this"));
  EXPECT_THAT(callsOf("args"),
              ElementsAre("direct:f@12:3", "direct:f@13:3 0:forwards=1",
                          "direct:f@14:3", "direct:f@15:3",
                          "direct:f@16:3 0:forwards=0",
                          "direct:g@17:3 0:live:static,static 1:forwards=1 "
                          "2:forwards=0 3:forwards=0"));
}

TEST_F(UnsafetyScoreExtractorTest, CallSiteArgumentsProvenLive) {
  extract(R"cpp(
void f(int *);
void two(int *, int *);
void address() { int x = 0; f(&x); }
void copy() { int x = 0; int *q = &x; f(q); }
void both() { int x = 0; two(&x, &x); }
void either(bool b) { int x = 0, y = 0; f(b ? &x : &y); }
void again() { int x = 0; f(&x); f(&x); }
void dangling() {
  int *d;
  {
    int z = 0;
    d = &z;
  }
  f(d);
}
)cpp",
          LifetimeSafetyArgs);
  EXPECT_THAT(callsOf("address"), ElementsAre("direct:f@4:29 0:live"));
  EXPECT_THAT(callsOf("copy"), ElementsAre("direct:f@5:39 0:live"));
  // What a callee does with what it is given is its own concern.
  EXPECT_THAT(callsOf("both"), ElementsAre("direct:two@6:26 0:live 1:live"));
  EXPECT_THAT(callsOf("either"), ElementsAre("direct:f@7:41 0:live"));
  EXPECT_THAT(callsOf("again"),
              ElementsAre("direct:f@8:27 0:live", "direct:f@8:34 0:live"));
  // The lifetime safety analysis reports this one.
  EXPECT_THAT(callsOf("dangling"), ElementsAre("direct:f@15:3"));
}

TEST_F(UnsafetyScoreExtractorTest, CallSiteArgumentsTrappedOnNull) {
  compiled();
  extract(R"cpp(
void attr(int *, int *) __attribute__((nonnull(2)));
void param(int *p __attribute__((nonnull)));
void nullability(int *_Nonnull);
void calls(int *p, int *q, int *r) {
  attr(p, p);
  param(q);
  nullability(r);
}
)cpp",
          {"-std=c++20", "-fsanitize=nonnull-attribute,nullability-arg"});
  EXPECT_THAT(callsOf("calls"),
              ElementsAre("direct:attr@6:3 0:forwards=0 1:forwards=0",
                          "direct:param@7:3 0:forwards=1",
                          "direct:nullability@8:3 0:forwards=2"));
}

TEST_F(UnsafetyScoreExtractorTest, NonNullParametersAreChargedAtTheCalls) {
  extract(R"cpp(
int deref(int *_Nonnull p) { return *p; }
int once(int *q) { return deref(q); }
int twice(int *q) { return deref(q) + deref(q); }
int proven(int x, int *q) {
  if (q)
    return deref(q);
  return deref(&x);
}
)cpp");
  // The callee dereferences what it was promised; each call converts its
  // argument, and a second conversion of the same variable cannot be the
  // first to find it null.
  EXPECT_THAT(obligationsOf("deref"), ElementsAre("lifetime@2:37=exported:0"));
  EXPECT_THAT(obligationsOf("once"), ElementsAre("null@3:33"));
  EXPECT_THAT(obligationsOf("twice"),
              UnorderedElementsAre("null@4:34", "null@4:45=known-non-null",
                                   "overflow@4:37"));
  EXPECT_THAT(obligationsOf("proven"), ElementsAre("null@7:18=known-non-null",
                                                   "null@8:16=known-non-null"));
}

TEST_F(UnsafetyScoreExtractorTest, ConversionsToNonNull) {
  extract(R"cpp(
int *unknown();
int *_Nonnull get() { return unknown(); }
struct S { int *_Nonnull m; int *_Nonnull d = unknown(); };
int conv(S *s) {
  int *_Nonnull a = unknown();
  int *_Nonnull b = a;
  b = unknown();
  s->m = unknown();
  int *c = (int *_Nonnull)unknown();
  int *_Nonnull e = static_cast<int *_Nonnull>(c);
  return *a + *b + *c + *e + *s->m + *get();
}
)cpp");
  // Returning, initializing, assigning and casting convert; a value already
  // declared non-null (or known to be, as `c` once the cast made it so) does
  // not need to be.
  EXPECT_THAT(obligationsOf("get"), ElementsAre("null@3:30"));
  EXPECT_THAT(obligationsOf("S"), ElementsAre("null@4:47"));
  EXPECT_THAT(obligationsOf("conv"),
              UnorderedElementsAre(
                  "null@6:21", "null@8:5", "null@9:8", "null@9:4",
                  "lifetime@9:4=exported:0", "escape@9:8", "null@10:12",
                  "null@11:21=known-non-null", "lifetime@12:10",
                  "overflow@12:13", "lifetime@12:15", "overflow@12:18",
                  "null@12:20=known-non-null", "lifetime@12:20",
                  "overflow@12:23", "lifetime@12:25", "overflow@12:28",
                  "lifetime@12:30=opaque:0", "null@12:32=known-non-null",
                  "lifetime@12:32=exported:0", "overflow@12:36",
                  "lifetime@12:38"));
}

TEST_F(UnsafetyScoreExtractorTest, NonNullThroughTypedefsAndPragmas) {
  extract(R"cpp(
typedef int *_Nonnull NonNullInt;
int viaTypedef(NonNullInt p) { return *p; }
#pragma clang assume_nonnull begin
int assumed(int *p);
#pragma clang assume_nonnull end
int calls(int *q, int *r) { return viaTypedef(q) + assumed(r); }
)cpp");
  EXPECT_THAT(obligationsOf("viaTypedef"),
              ElementsAre("lifetime@3:39=exported:0"));
  EXPECT_THAT(obligationsOf("calls"),
              UnorderedElementsAre("null@7:47", "null@7:60", "overflow@7:50"));
}

TEST_F(UnsafetyScoreExtractorTest, NonNullParametersAsTheCallersSeeThem) {
  extract(R"cpp(
int added(int *p);
int added(int *_Nonnull p) { return *p; }
int attr(int *p);
int attr(int *p __attribute__((nonnull))) { return *p; }
int first(int *_Nonnull p);
int first(int *_Nonnull p) { return *p; }
int taken(int *p __attribute__((nonnull))) { int **pp = &p; return **pp; }
)cpp");
  // The callers see the other declarations: a definition adding `_Nonnull`
  // or `nonnull` is not trusted. A `nonnull` parameter whose address is
  // taken may change.
  EXPECT_THAT(obligationsOf("added"),
              ElementsAre("null@3:37", "lifetime@3:37=exported:0"));
  EXPECT_THAT(obligationsOf("attr"),
              ElementsAre("null@5:52", "lifetime@5:52=exported:0"));
  EXPECT_THAT(obligationsOf("first"), ElementsAre("lifetime@7:37=exported:0"));
  EXPECT_THAT(obligationsOf("taken"), testing::Contains("null@8:68"));
}

TEST_F(UnsafetyScoreExtractorTest, NonNullParametersOfEveryDeclaration) {
  extract(R"cpp(
int header(int *_Nonnull p);
int header(int *p) { return *p; }
int before(int *_Nonnull p);
int before(int *p);
int before(int *p) { return *p; }
__attribute__((nonnull)) int abefore(int *p);
int abefore(int *p);
int abefore(int *p) { return *p; }
struct B { virtual int f(int *p); };
struct D : B { int f(int *_Nonnull p) override { return *p; } };
struct E : B { __attribute__((nonnull)) int f(int *p) override { return *p; } };
)cpp");
  // A declaration in a header annotates the definition. But one before the
  // header, which other translation units do not see, does not, nor does
  // an override of a method callers may call without the annotation.
  EXPECT_THAT(obligationsOf("header"), ElementsAre("lifetime@3:29=exported:0"));
  EXPECT_THAT(obligationsOf("before"),
              ElementsAre("null@6:29", "lifetime@6:29=exported:0"));
  EXPECT_THAT(obligationsOf("abefore"),
              ElementsAre("null@9:30", "lifetime@9:30=exported:0"));
  EXPECT_THAT(obligationsOf("D::f"), testing::Contains("null@11:57"));
  EXPECT_THAT(obligationsOf("E::f"), testing::Contains("null@12:73"));
}

TEST_F(UnsafetyScoreExtractorTest, NonNullParametersChangedThroughAliases) {
  extract(R"cpp(
void g(int *&);
int *h();
__attribute__((nonnull)) int f1(int *p) { int *&r = p; r = h(); return *p; }
__attribute__((nonnull)) int f2(int *p) { g(p); return *p; }
__attribute__((nonnull)) int f3(int *p) { [&] { p = h(); }(); return *p; }
__attribute__((nonnull)) int f4(int *p) { int *q = p; return *p + *q; }
)cpp");
  // A use of a `nonnull` parameter other than reading it may change it.
  EXPECT_THAT(obligationsOf("f1"), testing::Contains("null@4:72"));
  EXPECT_THAT(obligationsOf("f2"), testing::Contains("null@5:56"));
  EXPECT_THAT(obligationsOf("f3"), testing::Contains("null@6:70"));
  EXPECT_THAT(obligationsOf("f4"),
              testing::Contains("null@7:67=known-non-null"));
  EXPECT_THAT(obligationsOf("f4"),
              testing::Not(testing::Contains("null@7:62")));
}

TEST_F(UnsafetyScoreExtractorTest, DefinitionsRecordNonNullReturns) {
  extract(R"cpp(
int *_Nonnull nonnull();
int *_Nonnull nonnull() { static int x; return &x; }
int *plain() { static int x; return &x; }
)cpp");
  EXPECT_TRUE(summaryOf(declNamed("nonnull"))->Definition->NonNullReturn);
  EXPECT_FALSE(summaryOf(declNamed("plain"))->Definition->NonNullReturn);
}

TEST_F(UnsafetyScoreExtractorTest, NonNullResultsOfUnknownCallees) {
  extract(R"cpp(
typedef int *_Nonnull (*Fn)(void);
Fn get_fn(void);
int use() { return *get_fn()(); }
)cpp");
  // The callee names no declaration holding the pointer: the trust is
  // listed as that of an unknown callee.
  EXPECT_THAT(obligationsOf("use"),
              testing::Contains("null@4:21=unchecked-annotation"));
  const UnsafetyScoreEntitySummary *S = summaryOf(declNamed("use"));
  ASSERT_EQ(S->TrustedDeclarations.size(), 1u);
  EXPECT_EQ(S->TrustedDeclarations[0].Name, "(indirect callee)");
  EXPECT_TRUE(S->TrustedDeclarations[0].Holder);
}

TEST_F(UnsafetyScoreExtractorTest, NonNullAttributes) {
  extract(R"cpp(
__attribute__((nonnull)) int all(int *p) { return *p; }
int one(int *p __attribute__((nonnull))) { return *p; }
int reset(int *p __attribute__((nonnull)), int *q) { p = q; return *p; }
__attribute__((returns_nonnull)) int *make(int *p) { return p; }
int use(int *a, int *b, int *c) { return all(a) + one(b) + *make(c); }
)cpp");
  // The attribute declares the parameter non-null, but not where the body
  // assigns it (which is not a conversion: its type is not non-null).
  EXPECT_THAT(obligationsOf("all"), ElementsAre("lifetime@2:51=exported:0"));
  EXPECT_THAT(obligationsOf("one"), ElementsAre("lifetime@3:51=exported:0"));
  EXPECT_THAT(obligationsOf("reset"),
              ElementsAre("null@4:68", "lifetime@4:68=opaque:0"));
  EXPECT_THAT(obligationsOf("make"), ElementsAre("null@5:61"));
  EXPECT_THAT(obligationsOf("use"),
              UnorderedElementsAre("null@6:46", "null@6:55", "overflow@6:49",
                                   "overflow@6:58", "lifetime@6:60=opaque:2"));
}

TEST_F(UnsafetyScoreExtractorTest, NonNullCastsAndAliases) {
  extract(R"cpp(
void sink(void *);
void viaCast(int *q) {
  int *_Nonnull p = (int *_Nonnull)q;
  (void)*p;
}
void aliases(int *_Nonnull *pp, int **qq, int *_Nonnull p) {
  int **q = pp;
  int *_Nonnull *r = qq;
  int *&ref = p;
  sink(pp);
  int *const *ok = qq;
}
)cpp");
  // Casting to non-null is a conversion. Aliases that disagree about what is
  // non-null below the outer pointer are not charged: the rule is local.
  EXPECT_THAT(obligationsOf("viaCast"),
              UnorderedElementsAre("null@4:21", "lifetime@5:9=exported:0"));
  EXPECT_THAT(obligationsOf("aliases"), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, NonNullGlobals) {
  extract(R"cpp(
int *unknown();
int x;
int *_Nonnull g = unknown();
constinit int *_Nonnull c = nullptr;
int *_Nonnull ok = &x;
int *_Nonnull zero;
)cpp");
  // What initializes a global escapes, safely if it is static storage.
  EXPECT_THAT(obligationsOf("g"), ElementsAre("null@4:19", "escape@4:15"));
  EXPECT_THAT(obligationsOf("c"), ElementsAre("null@5:29"));
  EXPECT_THAT(obligationsOf("ok"), ElementsAre("null@6:20=known-non-null",
                                               "escape@6:15=static-storage"));
  // Zero-initialization converts nothing.
  EXPECT_THAT(obligationsOf("zero"), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, NonNullFromSystemTemplates) {
  extract(R"cpp(
# 1 "box.h" 1 3
template <class T> struct Box {
  T v;
  T &get() { return v; }
};
struct Plain { int *_Nonnull p; };
# 7 "input.cc" 2
int box(Box<int *_Nonnull> &b, Plain &pl) { return *b.get() + *b.v + *pl.p; }
)cpp");
  // The library may store null in what only became non-null by
  // instantiating its template.
  EXPECT_THAT(obligationsOf("box"),
              UnorderedElementsAre("null@9:52", "lifetime@9:52=opaque:0",
                                   "overflow@9:61", "null@9:63",
                                   "lifetime@9:63=opaque:0", "overflow@9:68",
                                   "lifetime@9:70=opaque:1"));
}

TEST_F(UnsafetyScoreExtractorTest, AssumptionsDoNotDischargeConversions) {
  extract(R"cpp(
void f(int *_Nonnull);
void builtin(int *p) {
  __builtin_assume(p != nullptr);
  f(p);
}
void attribute(int *p) {
  [[assume(p != nullptr)]];
  f(p);
}
)cpp");
  EXPECT_THAT(obligationsOf("builtin"), ElementsAre("null@5:5"));
  EXPECT_THAT(obligationsOf("attribute"), ElementsAre("null@9:5"));
}

TEST_F(UnsafetyScoreExtractorTest, DeducedTypesKeepOrDropNullability) {
  extract(R"cpp(
int *_Nonnull nn();
template <class T> int deref(T p) { return *p; }
int deduced() {
  auto p = nn();
  return *p + deref(nn());
}
)cpp");
  // Deduction keeps the nullability of `auto p`, whose initializer needs no
  // conversion (if every translation unit sees `nn` returning non-null),
  // but `deref<int *>` drops it, so its body is charged. Each call of `nn`
  // lists it as trusted.
  EXPECT_THAT(obligationsOf("deduced"),
              UnorderedElementsAre("null@5:12=unchecked-annotation",
                                   "overflow@6:13", "lifetime@6:10",
                                   "null@6:21=unchecked-annotation"));
  EXPECT_THAT(obligationsOf(declNamed("deref")),
              UnorderedElementsAre("null@3:44", "lifetime@3:44=exported:0"));
}

TEST_F(UnsafetyScoreExtractorTest, NonNullBlocks) {
  extract(R"cpp(
void keep(void *);
void blocks(int *q) {
  int (^b)(int *_Nonnull) = ^(int *_Nonnull p) { return *p; };
  keep((void *)b);
  ^(int *_Nonnull p) { return *p; }(q);
}
)cpp",
          {"-std=c++20", "-fblocks"});
  // A block trusts its parameters declared non-null, wherever it is called
  // from; a call converts its arguments.
  EXPECT_THAT(
      obligationsOf("blocks"),
      UnorderedElementsAre("lifetime@4:57", "null@6:37", "lifetime@6:31"));
  // The block called at once is code of the function: what it does with its
  // argument is charged in it, not as an indirect call's.
}

TEST_F(UnsafetyScoreExtractorTest, NonNullThroughReferences) {
  extract(R"cpp(
struct F { int *_Nonnull const &m; };
static int *_Nonnull g;
static int *unknown();
static int *_Nonnull const &rf() { return g; }
static int *_Nonnull const &bad() { return unknown(); }
static int refs(int *q) {
  int *_Nonnull const &r = q;
  F f{q};
  return *r + *rf() + *f.m;
}
)cpp",
          {"-std=c++20", "-Wno-everything"});
  // Binding a reference to a pointer declared non-null converts, as
  // initializing one does; `q` is known to be non-null after that. The
  // reference returned binds a temporary, which the analysis reports.
  EXPECT_THAT(obligationsOf("bad"), ElementsAre("null@6:44", "lifetime@6:44"));
  EXPECT_THAT(obligationsOf("refs"),
              UnorderedElementsAre("null@8:28", "null@9:7=known-non-null",
                                   "lifetime@10:10=opaque:0", "overflow@10:13",
                                   "lifetime@10:15", "overflow@10:21",
                                   "lifetime@10:23=opaque:0"));
}

TEST_F(UnsafetyScoreExtractorTest, NonNullIsTrustedAsDeclared) {
  extract(R"cpp(
struct S { int *_Nonnull p; };
int f(int *_Nonnull p);
int (*fp)(int *) = (int (*)(int *))f;
int *_Nonnull g();
int read(S &s, int *_Nonnull *pp) { return *s.p + **pp + *g(); }
void left() {
  S s{};
  int *_Nonnull u;
  (void)s; (void)u;
}
int none(int *p) { return 0; }
static int internal(int *p) { return 0; }
inline int inl(int *p) { return 0; }
template <class T> int tmpl(T *p) { return 0; }
int useTmpl() { return tmpl<int>(nullptr) + inl(nullptr); }
int variadic(int, ...) { return 0; }
int noParams() { return 0; }
)cpp");
  // A value declared non-null is trusted, however it got there: only
  // conversions are charged, not zero- or default-initialization, nor
  // what is called through a pointer of another type.
  EXPECT_THAT(obligationsOf("read"),
              UnorderedElementsAre("lifetime@6:44=opaque:0", "overflow@6:49",
                                   "lifetime@6:51=opaque:1", "null@6:52",
                                   "lifetime@6:52=exported:1", "overflow@6:56",
                                   "lifetime@6:58",
                                   "null@6:59=unchecked-annotation"));
  EXPECT_THAT(obligationsOf("left"), IsEmpty());
  // Every definition has a summary, which says the link unit defines it,
  // even if it records nothing, so that reports count it.
  for (StringRef Name :
       {"none", "variadic", "noParams", "internal", "inl", "tmpl"}) {
    const UnsafetyScoreEntitySummary *S = summaryOf(declNamed(Name));
    ASSERT_NE(S, nullptr) << Name.str();
    EXPECT_TRUE(S->Definition) << Name.str();
    EXPECT_TRUE(S->empty()) << Name.str();
  }
  // Code calling an inline function or an implicit instantiation has a
  // copy of its own: its calls carry nothing.
  EXPECT_THAT(callsOf("useTmpl"), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, NonNullPointerArithmetic) {
  extract(R"cpp(
static void arith(int *_Nonnull p, int *_Nonnull *pp) {
  p = p + 1;
  p++;
  p -= 5;
  *pp = *pp + 1;
}
)cpp");
  // Arithmetic does not make a non-null pointer null (or violates its Bounds
  // obligation). Storing it back where it was loaded from lets nothing new
  // escape, as `+=` does not.
  EXPECT_THAT(obligationsOf("arith"),
              UnorderedElementsAre(
                  "bounds@3:9=exported:0", "bounds@4:4", "bounds@5:5",
                  "null@6:9", "lifetime@6:9=exported:1", "bounds@6:13=opaque:1",
                  "null@6:3=known-non-null", "lifetime@6:3=exported:1"));
}

TEST_F(UnsafetyScoreExtractorTest, NullabilityReturnPrecondition) {
  compiled();
  extract(R"cpp(
int *unknown();
int *_Nonnull trusted(int *_Nonnull p) { return unknown(); }
int *_Nonnull untrusted(int *p);
int *_Nonnull untrusted(int *_Nonnull p) { return unknown(); }
constexpr int *_Nonnull constant() { return nullptr; }
struct C { int *_Nonnull p; constexpr C(int *q) : p(q) {} };
)cpp",
          {"-std=c++20", "-fsanitize=nullability"});
  // The return is checked; a constant evaluation checks nothing.
  EXPECT_THAT(obligationsOf("trusted"), ElementsAre("null@3:49=sanitizer"));
  EXPECT_THAT(obligationsOf("untrusted"), ElementsAre("null@5:51=sanitizer"));
  EXPECT_THAT(obligationsOf("constant"), ElementsAre("null@6:45"));
  EXPECT_THAT(obligationsOf("C::C"),
              ElementsAre("null@7:53", "escape@7:51=into:this"));
}

TEST_F(UnsafetyScoreExtractorTest, NullabilitySanitizers) {
  compiled();
  extract(R"cpp(
int *unknown();
void arg(int *_Nonnull);
void attr(int *) __attribute__((nonnull));
int *_Nonnull ret() { return unknown(); }
__attribute__((returns_nonnull)) int *attrRet() { return unknown(); }
void conversions(int *_Nonnull *pp) {
  arg(unknown());
  attr(unknown());
  int *_Nonnull local = unknown();
  *pp = unknown();
  static int *_Nonnull s = unknown();
  (void)(int *_Nonnull)unknown();
}
)cpp",
          {"-std=c++20", "-fsanitize=nullability,nonnull-attribute,"
                         "returns-nonnull-attribute"});
  // Code generation checks arguments, returns and stores, but not casts,
  // nor the initialization of a static variable.
  EXPECT_THAT(obligationsOf("ret"), ElementsAre("null@5:30=sanitizer"));
  EXPECT_THAT(obligationsOf("attrRet"), ElementsAre("null@6:58=sanitizer"));
  EXPECT_THAT(obligationsOf("conversions"),
              UnorderedElementsAre("null@8:7=sanitizer", "null@9:8=sanitizer",
                                   "null@10:25=sanitizer",
                                   "null@11:7=sanitizer", "null@11:3",
                                   "lifetime@11:3=exported:0", "escape@11:7",
                                   "null@12:28", "escape@12:24", "null@13:9"));
}

TEST_F(UnsafetyScoreExtractorTest, NullabilitySanitizersThatRecover) {
  compiled();
  CodeGenOpts.SanitizeRecover.set(SanitizerKind::NonnullAttribute, true);
  extract(R"cpp(
int *unknown();
void both(int *_Nonnull p __attribute__((nonnull)));
void conversions() { both(unknown()); }
)cpp",
          {"-std=c++20", "-fsanitize=nullability-arg,nonnull-attribute"});
  // Either check that stops traps.
  EXPECT_THAT(obligationsOf("conversions"), ElementsAre("null@4:27=sanitizer"));
}

TEST_F(UnsafetyScoreExtractorTest, CallKinds) {
  extract(R"cpp(
struct B {
  virtual void v(int *);
  void m(int *);
  int operator[](int *) const;
  static void s(int *);
};
struct F final : B {
  void v(int *) override;
};
struct C {
  C(int *);
  C(const C &) = default;
};
bool operator==(const C &, int *);
void calls(B &b, F &f, int *p) {
  b.v(p);
  b.B::v(p);
  f.v(p);
  b.m(p);
  b[p];
  B::s(p);
  C c(p);
  C copy = c;
  c == p;
}
)cpp");
  // The implicit object argument forwards the object of the caller for the
  // Cast and Union obligations about it (`p->f()` charges its own
  // dereference); the object a constructor constructs here is not the
  // caller's.
  EXPECT_THAT(
      callsOf("calls"),
      ElementsAre("virtual:B::v@17:5 0:forwards=2 this:forwards=0",
                  "direct:B::v@18:8 0:forwards=2 this:forwards=0",
                  "direct:F::v@19:5 0:forwards=2 this:forwards=1",
                  "direct:B::m@20:5 0:forwards=2 this:forwards=0",
                  "direct:B::operator[]@21:6 0:forwards=2 this:forwards=0",
                  "direct:B::s@22:3 0:forwards=2",
                  "direct:C::C@23:5 0:forwards=2 this:own",
                  "direct:operator==@25:5 1:forwards=2"));
  EXPECT_THAT(addressTakenOf("calls"), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, IndirectCalls) {
  extract(R"cpp(
namespace std {
template <typename> class function;
template <typename R, typename... A> class function<R(A...)> {
public:
  R operator()(A...) const;
};
} // namespace std
struct S { void m(int *); };
void calls(void (*fp)(int *, int **, int &), std::function<void(int *)> &fn,
           void (S::*mp)(int *), S &s, int *p) {
  int x = 0;
  int *q = &x;
  fp(&x, &q, x);
  fn(p);
  (s.*mp)(nullptr);
}
)cpp");
  // An indirect call records what each argument passes, for the
  // whole-program step to charge what any callee may do with it, one
  // Lifetime, Bounds and Escape obligation for a pointer (however many
  // levels it has), one Escape obligation for the object a reference
  // designates (`x`, and `s` for the call through a member pointer, neither
  // dereferenced nor indexed, as a reference parameter is not in a body).
  // Without the lifetime safety analysis, no argument is known to be live.
  // The argument `p` is the caller's parameter: forwarded to its callers
  // (that the callee may end it is its own, as for a known callee). Null
  // passes nothing.
  EXPECT_THAT(
      callsOf("calls"),
      ElementsAre("indirect@14:3", "indirect@15:7 0:forwards=4",
                  "indirect@16:3 0:live:static,static this:forwards=3"));
  EXPECT_THAT(unresolvedOf("calls"),
              ElementsAre("indirect:0=pointer", "indirect:1=pointer",
                          "indirect:2=reference", "indirect:0=pointer",
                          "indirect:this=reference"));
  EXPECT_THAT(ofCategory(obligationsOf("calls"), "escape"), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, IndirectCallsPassHolders) {
  extract(R"cpp(
struct Pair { int *a; int *b; };
struct Plain { int a; };
extern void (*sink)(Pair, Plain, int);
void calls(Pair p) { sink(p, Plain{}, 1); sink(Pair{}, {}, 2); }
)cpp");
  // A value holding pointers is one argument, however many it holds; one
  // holding none passes nothing a callee may make unsafe.
  EXPECT_THAT(unresolvedOf("calls"),
              ElementsAre("indirect:0=pointer", "indirect:0=pointer"));
}

TEST_F(UnsafetyScoreExtractorTest, UnknownCalleesOfClosuresAndStaticStorage) {
  extract(R"cpp(
# 1 "system.h" 3
namespace std {
template <class> class function;
template <class R, class... A> class function<R(A...)> {
public:
  template <class F> function(F);
};
template <class C> struct [[gsl::Pointer]] basic_string_view {
  basic_string_view(const C *);
  const C *p;
};
} // namespace std
# 14 "input.cc"
struct Obj { Obj(); };
Obj gobj;
void extfn(std::function<void()>);
void extsv(std::basic_string_view<char>);
void byValue() { int x = 0; extfn([x] { (void)x; }); }
void byRef() { int x = 0; extfn([&x] { ++x; }); }
void literal() { extsv("lit"); }
)cpp");
  // A type-erased callable passes what it wraps: a closure copying an `int`
  // holds no pointer, one capturing by reference does. A view of a string
  // literal, and the object of a construction of a variable of static
  // storage duration, are alive and outlive anything.
  EXPECT_THAT(unresolvedOf("byValue"), IsEmpty());
  EXPECT_THAT(unresolvedOf("byRef"), ElementsAre("extfn:0=pointer"));
  EXPECT_THAT(unresolvedOf("literal"),
              ElementsAre("extsv:0=pointer,live:static,static"));
  EXPECT_THAT(unresolvedOf("gobj"),
              ElementsAre("Obj::Obj:this=reference,static"));
}

TEST_F(UnsafetyScoreExtractorTest, IndirectCallsProtectedArguments) {
  extract(R"cpp(
void calls(void (*fp)(int *, int **)) {
  int x = 0;
  int *q = nullptr;
  fp(&x, &q);
}
)cpp",
          LifetimeSafetyArgs);
  // Only the Lifetime obligation of an argument is protected: a local may
  // not outlive where the callee stores it.
  EXPECT_THAT(unresolvedOf("calls"), ElementsAre("indirect:0=pointer,live",
                                                 "indirect:1=pointer,live"));
}

TEST_F(UnsafetyScoreExtractorTest, AddressTaken) {
  extract(R"cpp(
void target(int *);
void other(int *);
void called(int *);
void table(int *);
struct S {
  void m();
  static void s(int *);
};
void (*global)(int *) = target;
void take(void (*)(int *));
void uses(S &obj) {
  called(nullptr);
  (&called)(nullptr);
  take(other);
  auto mp = &S::m;
  void (*fp)(int *) = obj.s;
  constexpr void (*Table[])(int *) = {table};
}
)cpp");
  EXPECT_THAT(addressTakenOf("global"), ElementsAre("target"));
  // Only functions that may export obligations are recorded: a method may
  // export those about its object, and `take` those about the function
  // pointer it is given, which a cast may reinterpret.
  EXPECT_THAT(addressTakenOf("uses"),
              UnorderedElementsAre("other", "S::m", "S::s", "table"));
  EXPECT_THAT(callsOf("uses"),
              ElementsAre("direct:called@13:3 0:live:static,static",
                          "direct:called@14:3 0:live:static,static",
                          "direct:take@15:3"));
}

TEST_F(UnsafetyScoreExtractorTest, FunctionsWithOnlyCallsAreSummarized) {
  extract(R"cpp(
void f(int *);
void caller() { f(nullptr); }
void empty() {}
)cpp");
  EXPECT_THAT(callsOf("caller"),
              ElementsAre("direct:f@3:17 0:live:static,static"));
  // A function recording nothing has a summary with only its definition.
  ASSERT_NE(summaryOf(declNamed("empty")), nullptr);
  EXPECT_TRUE(summaryOf(declNamed("empty"))->empty());
}

TEST_F(UnsafetyScoreExtractorTest, WebKitCallArguments) {
  extract(std::string(WebKitMocks) + R"cpp(
void callee(Node *);
void plain(Plain *);
void protectedArg() {
  RefPtr<Node> node = getNode();
  callee(node.get());
}
void temporaryArg() { callee(RefPtr<Node>(getNode()).get()); }
void reportedArg() { callee(getNode()); }
void forwardedArg(Node *n) { callee(n); }
void plainArg(Plain *p) { plain(p); }
)cpp");
  // The CallArgs checker protects arguments as it protects the object of a
  // member call, a parameter included (the callers protect it). The calls
  // of `get`, which carries nothing, are not recorded. The argument of the
  // guardian, which the checker does not check, is decided by the family.
  EXPECT_THAT(
      callsOf("protectedArg"),
      ElementsAre(
          "direct:RefPtr<Node>::RefPtr@45:23 0:if:webkit-ref-counted this:own",
          "direct:callee@46:3 0:if:webkit-ref-counted"));
  EXPECT_THAT(callsOf("temporaryArg"),
              ElementsAre("direct:callee@48:23 0:if:webkit-ref-counted",
                          "direct:RefPtr<Node>::RefPtr@48:30 "
                          "0:if:webkit-ref-counted this:own"));
  // If the checker would report it, it is in an excluded file.
  EXPECT_THAT(callsOf("reportedArg"),
              ElementsAre("direct:callee@49:22 0:if:webkit-ref-counted"));
  EXPECT_THAT(
      callsOf("forwardedArg"),
      ElementsAre("direct:callee@50:30 0:if:webkit-ref-counted,forwards=0"));
  EXPECT_THAT(callsOf("plainArg"),
              ElementsAre("direct:plain@51:27 0:forwards=0"));
}

TEST_F(UnsafetyScoreExtractorTest, CopiesOfParameters) {
  extract(R"cpp(
struct S { int m; S *next; };
int arithmetic(int *p) { return *(p + 1); }
int conditional(int *p, bool b) { return *(b ? p : p); }
int self(int *p) { p = p; return *p; }
int addressTaken(int *p) { (void)&p; return *p; }
int reference(int *const &p) { return *p; }
int captured(int *p) { auto l = [p] { return *p; }; return l() + *p; }
int aggregate(int *p) { struct A { int *q; } a = {p}; return *a.q; }
int either(int *p, int *q, bool b) { return *(b ? p : q); }
int loaded(S *p) { return p->next->m; }
)cpp",
          LifetimeSafetyArgs);
  EXPECT_THAT(obligationsOf("arithmetic"),
              UnorderedElementsAre("bounds@3:37=exported:0", "null@3:33",
                                   "lifetime@3:33=exported:0"));
  EXPECT_THAT(obligationsOf("conditional"),
              ElementsAre("null@4:42", "lifetime@4:42=exported:0"));
  EXPECT_THAT(obligationsOf("self"),
              ElementsAre("null@5:34", "lifetime@5:34=exported:0"));
  // An alias may change it (to anything): what the caller knows does not
  // decide it, but it is still charged at the calls.
  EXPECT_THAT(obligationsOf("addressTaken"),
              ElementsAre("null@6:45", "lifetime@6:45"));
  EXPECT_THAT(obligationsOf("reference"),
              ElementsAre("null@7:39", "lifetime@7:39=exported:0"));
  // The capture is charged where the lambda is called (it may run later);
  // copying `p` into it does not change `p`.
  EXPECT_THAT(obligationsOf("operator()"),
              ElementsAre("null@8:46", "lifetime@8:46=opaque:this"));
  EXPECT_THAT(
      obligationsOf("captured"),
      ElementsAre("overflow@8:64", "null@8:66", "lifetime@8:66=exported:0"));
  EXPECT_THAT(obligationsOf("aggregate"),
              ElementsAre("null@9:62", "lifetime@9:62=opaque:0"));
  // Several parameters: an Opaque export of each.
  EXPECT_THAT(obligationsOf("either"),
              ElementsAre("null@10:45", "lifetime@10:45=opaque:0"));
  // Loaded through the parameter: provided by the caller, not decided by it.
  EXPECT_THAT(obligationsOf("loaded"),
              UnorderedElementsAre("null@11:28", "lifetime@11:28=exported:0",
                                   "null@11:34", "lifetime@11:34=opaque:0"));
}

TEST_F(UnsafetyScoreExtractorTest, CoroutinesAreNotVouched) {
  extract(R"cpp(
namespace std {
template <typename R, typename...> struct coroutine_traits {
  using promise_type = typename R::promise_type;
};
template <typename P = void> struct coroutine_handle {
  static coroutine_handle from_address(void *) noexcept;
};
template <> struct coroutine_handle<void> {
  template <typename P> coroutine_handle(coroutine_handle<P>) noexcept;
  static coroutine_handle from_address(void *) noexcept;
};
} // namespace std
struct Awaiter {
  bool await_ready() noexcept;
  void await_suspend(std::coroutine_handle<>) noexcept;
  void await_resume() noexcept;
};
struct Task {
  struct promise_type {
    Task get_return_object();
    Awaiter initial_suspend() noexcept;
    Awaiter final_suspend() noexcept;
    void return_value(int);
    void unhandled_exception();
  };
};
Task co(int *p) {
  co_await Awaiter();
  co_return *p;
}
)cpp",
          LifetimeSafetyArgs);
  // The caller's object may have ended when the coroutine resumes: the
  // analysis, which does not model that, does not vouch for it, so what its
  // callers pass decides nothing unless it is static storage.
  EXPECT_THAT(obligationsOf("co"),
              testing::IsSupersetOf({"lifetime@30:13=exported:0"}));
  EXPECT_FALSE(summaryOf(declNamed("co"))->Definition->LifetimeVouched);
}

TEST_F(UnsafetyScoreExtractorTest, ParameterDereferencesAreDecidedAtCalls) {
  extract(R"cpp(
struct S { int m; ~S(); void reset(); int get() const; };
int destroyed(S *p) { p->~S(); return p->m; }
int constCall(S *p) { return p->get() + p->m; }
void two(S *, S *);
void distinct() { S x, y; two(&x, &y); }
void same() { S x; two(&x, &x); }
void object(S *);
void viaObject() { S x; x.reset(); object(&x); }
)cpp",
          LifetimeSafetyArgs);
  // What depends on a parameter is exported, and decided where the call is
  // made. Whether the callee ends what it is given before using it is not
  // looked for: the analysis is trusted to see that. It reports the explicit
  // destructor call invalidating `*p` (although
  // -Wlifetime-safety-experimental-invalidation is off), so it does not
  // vouch for `destroyed`: what its callers pass does not decide its
  // exports. The use it reports is charged in the body.
  EXPECT_THAT(lifetimes(obligationsOf("destroyed")),
              ElementsAre("lifetime@3:24=exported:0",
                          "lifetime@3:40=exported:0", "lifetime@3:42"));
  EXPECT_FALSE(summaryOf(declNamed("destroyed"))->Definition->LifetimeVouched);
  EXPECT_TRUE(summaryOf(declNamed("constCall"))->Definition->LifetimeVouched);
  EXPECT_THAT(
      lifetimes(obligationsOf("constCall")),
      ElementsAre("lifetime@4:31=exported:0", "lifetime@4:42=exported:0"));
  EXPECT_THAT(callsOf("distinct"),
              ElementsAre("direct:two@6:27 0:live,own 1:live,own"));
  EXPECT_THAT(callsOf("same"),
              ElementsAre("direct:two@7:20 0:live,own 1:live,own"));
  EXPECT_THAT(callsOf("viaObject"),
              ElementsAre("direct:S::reset@9:27 this:own",
                          "direct:object@9:36 0:live,own"));
}

const char *const VouchedCallees = R"cpp(
int freed(int *p) { delete p; return *p; }
int read(int *p) { return *p; }
int caller() { int x = 0; return freed(&x) + read(&x); }
)cpp";

TEST_F(UnsafetyScoreExtractorTest, DefinitionsRecordWhetherTheyAreVouched) {
  extract(VouchedCallees, LifetimeSafetyArgs);
  // The analysis warns in `freed`: it does not vouch for it. What a function
  // is given is exported as an Argument either way, and the whole-program
  // step lets what the analysis of a caller credits decide it only for a
  // function the analysis vouches for (FunctionDefinition::LifetimeVouched).
  // The use after `delete` it reports is charged in the body.
  EXPECT_THAT(lifetimes(obligationsOf("freed")),
              ElementsAre("lifetime@2:38=exported:0", "lifetime@2:38#1"));
  EXPECT_THAT(lifetimes(obligationsOf("read")),
              ElementsAre("lifetime@3:27=exported:0"));
  EXPECT_FALSE(summaryOf(declNamed("freed"))->Definition->LifetimeVouched);
  EXPECT_TRUE(summaryOf(declNamed("read"))->Definition->LifetimeVouched);
  EXPECT_THAT(callsOf("caller"), ElementsAre("direct:freed@4:34 0:live",
                                             "direct:read@4:46 0:live"));
}

TEST_F(UnsafetyScoreExtractorTest, CalleesWithoutTheAnalysisAreNotVouched) {
  // Nor does the analysis vouch for a function of a translation unit that
  // does not enable it, though the use after `delete` it reports is charged
  // all the same.
  extract(VouchedCallees);
  EXPECT_THAT(lifetimes(obligationsOf("freed")),
              ElementsAre("lifetime@2:38=exported:0", "lifetime@2:38#1"));
  EXPECT_THAT(lifetimes(obligationsOf("read")),
              ElementsAre("lifetime@3:27=exported:0"));
  EXPECT_FALSE(summaryOf(declNamed("read"))->Definition->LifetimeVouched);
}

TEST_F(UnsafetyScoreExtractorTest, ForwardingReferences) {
  extract(R"cpp(
namespace std {
template <class T> struct remove_reference { using type = T; };
template <class T> struct remove_reference<T &> { using type = T; };
template <class T> struct remove_reference<T &&> { using type = T; };
template <class T>
T &&forward(typename remove_reference<T>::type &t) noexcept;
template <class T> typename remove_reference<T>::type &&move(T &&t) noexcept;
} // namespace std
int target(int *p);
template <class... A> int fwd(A &&...a) { return target(std::forward<A>(a)...); }
int deref(int *const &p) { return *p; }
int moved(int *&&p) { return target(std::move(p)); }
int temporary() { int x = 0; return fwd(&x); }
int parameter(int *q) { return fwd(q); }
int byConstReference() { int x = 0; return deref(&x); }
int byRvalueReference() { int x = 0; return moved(&x); }
)cpp",
          LifetimeSafetyArgs);
  // A forwarding function forwards what its reference parameters refer to.
  using namespace ast_matchers;
  std::vector<std::vector<std::string>> Forwarded;
  for (const auto &M :
       match(functionDecl(hasName("fwd"), isTemplateInstantiation()).bind("f"),
             AST->getASTContext()))
    if (const UnsafetyScoreEntitySummary *S =
            summaryOf(M.getNodeAs<NamedDecl>("f")))
      for (const CallSite &C : S->Calls)
        Forwarded.push_back({std::to_string(C.Arguments.size()),
                             C.Arguments.empty() || !C.Arguments[0].Forwards
                                 ? "none"
                                 : std::to_string(*C.Arguments[0].Forwards)});
  EXPECT_THAT(Forwarded, testing::Each(ElementsAre("1", "0")));
  EXPECT_THAT(callsOf("moved"),
              ElementsAre("direct:target@13:30 0:forwards=0"));
  EXPECT_THAT(obligationsOf("deref"),
              ElementsAre("null@12:35", "lifetime@12:35=exported:0"));
  // What the calls know about the pointers they pass by reference.
  EXPECT_THAT(callsOf("temporary"), ElementsAre(testing::EndsWith(" 0:live")));
  EXPECT_THAT(callsOf("byConstReference"),
              ElementsAre("direct:deref@16:44 0:live"));
  EXPECT_THAT(callsOf("byRvalueReference"),
              ElementsAre("direct:moved@17:45 0:live"));
  // Passing `q` by non-const reference lets the callee change it, so the
  // call does not forward it as it is: only what it is computed from.
  EXPECT_THAT(callsOf("parameter"), ElementsAre("direct:fwd@15:32 0:opaque=0"));
}

TEST_F(UnsafetyScoreExtractorTest, CallablesEscapingToSystemCode) {
  extract(R"cpp(
# 1 "system.h" 3
namespace std {
template <class It, class Cmp> void sort(It b, It e, Cmp c) { c(*b, *e); }
template <class T> struct hash;
template <class K> struct map {
  int at(K *k) { return hash<K>()(k); }
};
template <class F> struct function;
template <class R, class... A> struct function<R(A...)> {
  template <class G> function(G g);
  R operator()(A...) const;
};
template <class T> void algo(T *t) { process(t); }
} // namespace std
# 17 "input.cc"
struct Cmp { bool operator()(int *a, int *b) const; };
struct Key {};
template <> struct std::hash<Key> { int operator()(Key *k) const; };
struct Item {};
void process(Item *);
struct Fn { void operator()(int *) const; };
void sorted(int **v) { std::sort(v, v + 1, Cmp()); }
int hashed(Key *k) { std::map<Key> m; return m.at(k); }
void adl(Item *i) { std::algo(i); }
void stored() { std::function<void(int *)> f(Fn{}); }
void lambdas(int *p) {
  auto escapes = [](int *q) { return *q; };
  escapes(p);
  [](int *q) { return *q; }(p);
  void (*fp)(int *) = +[](int *q) { (void)*q; };
}
)cpp");
  // The call operators of what a system function is given may be called
  // where no call shows it. The code of a system function is not looked
  // into: what it calls without being given it (a specialization of
  // `std::hash`, a function found by argument-dependent lookup) is not seen.
  EXPECT_THAT(addressTakenOf("sorted"), ElementsAre("Cmp::operator()"));
  EXPECT_THAT(addressTakenOf("hashed"), IsEmpty());
  EXPECT_THAT(addressTakenOf("adl"), IsEmpty());
  EXPECT_THAT(addressTakenOf("stored"), ElementsAre("Fn::operator()"));
  // A lambda called at once does not escape.
  std::vector<std::string> Taken = addressTakenOf("lambdas");
  EXPECT_EQ(Taken.size(), 2u);
  EXPECT_THAT(callsOf("lambdas"), testing::SizeIs(2));
}

TEST_F(UnsafetyScoreExtractorTest, ImplicitConstructors) {
  extract(R"cpp(
int *global;
struct M { M(int *p = nullptr); };
struct Outer {
  M m;
  int x = *global;
  Outer();
  Outer(int) : m(nullptr) {}
};
Outer::Outer() {}
struct Holder { M m; int y = *global; };
void make() { Holder h; }
struct Base { Base(int *p); };
struct Derived : Base { using Base::Base; };
void inherit(int *p) { Derived d(p); }
)cpp");
  using namespace ast_matchers;
  auto CallsOfCtor = [&](unsigned NumParams) {
    std::vector<std::string> Result;
    for (const auto &Match :
         match(cxxConstructorDecl(ofClass(hasName("Outer")),
                                  parameterCountIs(NumParams),
                                  unless(isImplicit()), isDefinition())
                   .bind("c"),
               AST->getASTContext()))
      if (const UnsafetyScoreEntitySummary *S =
              summaryOf(Match.getNodeAs<NamedDecl>("c"))) {
        for (const CallSite &C : S->Calls)
          Result.push_back(toString(C.Kind).str() + ":" + nameOf(*C.Callee));
        for (const Obligation &O : S->Obligations)
          Result.push_back(toTestString(O));
      }
    return Result;
  };
  // The constructor Sema adds the initializer of `m` to calls `M::M`; the
  // default member initializer is charged to the class only.
  EXPECT_THAT(CallsOfCtor(0), ElementsAre("direct:M::M"));
  EXPECT_THAT(CallsOfCtor(1), ElementsAre("direct:M::M"));
  EXPECT_THAT(obligationsOf("Outer"),
              ElementsAre("null@6:11", "lifetime@6:11"));
  // The implicit constructor of `Holder` calls `M::M` where `h` is made.
  EXPECT_THAT(callsOf("make"), ElementsAre("direct:M::M@12:22 this:own"));
  // An inheriting constructor stands for the one it inherits.
  EXPECT_THAT(callsOf("inherit"),
              ElementsAre("direct:Base::Base@15:32 0:forwards=0 this:own"));
}

TEST_F(UnsafetyScoreExtractorTest, DefaultArgumentsOfRedeclarations) {
  extract(R"cpp(
int *global;
void f(int *p = global + 1);
void f(int *p);
void f(int *p) {}
)cpp");
  // The default argument is collected once, with the declaration writing it.
  EXPECT_THAT(obligationsOf("f"), ElementsAre("bounds@3:24"));
}

TEST_F(UnsafetyScoreExtractorTest, ExportedVerdict) {
  EXPECT_EQ(getVerdict(Mechanism::Exported), Verdict::Exported);
  EXPECT_FALSE(isConditional(Mechanism::Exported));
  EXPECT_EQ(mechanismFromString(toString(Mechanism::Exported)),
            Mechanism::Exported);
  for (CallKind K : {CallKind::Direct, CallKind::Virtual, CallKind::Indirect})
    EXPECT_EQ(callKindFromString(toString(K)), K);
  EXPECT_EQ(callKindFromString("nope"), std::nullopt);
}

//===----------------------------------------------------------------------===//
// Merging copies of obligations and summaries
//===----------------------------------------------------------------------===//

std::string merged(Mechanism By, std::vector<ConditionalVerdict> Conditional,
                   Mechanism OtherBy,
                   std::vector<ConditionalVerdict> OtherConditional) {
  mergeVerdict(By, Conditional, OtherBy, OtherConditional);
  std::string S = toString(By).str();
  for (const ConditionalVerdict &C : Conditional)
    S += "?" + toString(C.By).str();
  return S;
}

TEST_F(UnsafetyScoreExtractorTest, RedeclarationsAfterTheDefinition) {
  extract(R"cpp(
int deref(int *p) { return *p; }
int deref(int *p);
)cpp",
          LifetimeSafetyArgs);
  // What the analysis vouches for is the definition's, whatever is
  // declared after it.
  const UnsafetyScoreEntitySummary *S = summaryOf(declNamed("deref"));
  ASSERT_TRUE(S && S->Definition);
  EXPECT_TRUE(S->Definition->LifetimeVouched);
}

TEST_F(UnsafetyScoreExtractorTest, RangeForElementsAreTheRangesValues) {
  extract(R"cpp(
struct Value;
struct List { Value **b, **e; Value **begin() const; Value **end() const; };
int deref(Value *);
int each(List l) { int n = 0; for (Value *v : l) n += deref(v); return n; }
int own() { List l{}; int n = 0; for (Value *v : l) n += deref(v); return n; }
)cpp");
  // An element of a range-based for over a parameter is loaded through it
  // (the range and its iterators are implicit variables), not a value of
  // the function's own; one over a local is.
  EXPECT_THAT(callsOf("each"), ElementsAre("direct:deref@5:55 0:opaque=0"));
  EXPECT_THAT(callsOf("own"), ElementsAre("direct:deref@6:58"));
}

TEST_F(UnsafetyScoreExtractorTest, WhatIsNotAValueOfTheFunctionsOwn) {
  extract(R"cpp(
struct T { T *next() const; };
struct W { W(T *p, T *alloc = nullptr); T *p; };
int use(T *);
int useW(W);
int cycle(T *s) { T *v = s; s = v->next(); return use(s); }
int defaulted(T *p) { return useW(W(p)); }
T *heap();
int own(T *s, bool c) { T *t = c ? s : heap(); return use(t); }
struct Ty { T *p; bool same(Ty) const; };
int useTy(Ty);
int compared(Ty m, Ty *out) { Ty v = *out; return v.same(m) ? 0 : useTy(v); }
)cpp");
  // What a variable reads from one whose value is not known yet in the
  // fixpoint, and a default argument of `nullptr`, are not values of the
  // function's own: the arguments forward the parameter alone.
  EXPECT_THAT(callsOf("cycle"),
              testing::Contains("direct:use@6:51 0:opaque=0"));
  EXPECT_THAT(callsOf("defaulted"),
              testing::Contains("direct:useW@7:30 0:opaque=0"));
  // A const member function does not change the object.
  EXPECT_THAT(callsOf("compared"),
              testing::Contains("direct:useTy@12:67 0:opaque=1"));
  // What `heap()` returns is: the call is charged too.
  EXPECT_THAT(callsOf("own"),
              ElementsAre("direct:use@9:55 0:local:forwards=0"));
}

TEST_F(UnsafetyScoreExtractorTest, ExportsOfSeveralParametersAndCaptures) {
  extract(R"cpp(
struct Weight { double a, b; };
int *get(Weight, int *);
void storeWP(Weight w, int *p) { static int *gp; gp = get(w, p); }
void storePW(int *p, Weight w) { static int *gp; gp = get(w, p); }
int copied(int *p) { auto L = [p] { return *p; }; L(); return *p; }
)cpp");
  // Of the parameters a value may come from, those that may pass a pointer,
  // whatever their order.
  EXPECT_THAT(obligationsOf("storeWP"), ElementsAre("escape@4:53=opaque:1"));
  EXPECT_FALSE(summaryOf(declNamed("storeWP"))->ExportedFor.count(0));
  EXPECT_THAT(obligationsOf("storePW"), ElementsAre("escape@5:53=opaque:0"));
  EXPECT_FALSE(summaryOf(declNamed("storePW"))->ExportedFor.count(1));
  // What a lambda does with its copy of a parameter does not change the
  // parameter.
  EXPECT_THAT(lifetimes(obligationsOf("copied")),
              ElementsAre("lifetime@6:63=exported:0"));
}

TEST(UnsafetyScoreMergeTest, WorstVerdictWins) {
  ConditionalVerdict RefCounted{Mechanism::WebKitRefCounted};
  std::vector<std::pair<Mechanism, std::vector<ConditionalVerdict>>> Order = {
      {Mechanism::None, {}},
      {Mechanism::None, {RefCounted}},
      {Mechanism::Sanitizer, {}},
      {Mechanism::KnownNonNull, {}}};
  // From worst to best; whichever comes first, the worse is kept.
  for (size_t I = 0; I < Order.size(); ++I)
    for (size_t J = I; J < Order.size(); ++J) {
      std::string Expected = merged(Order[I].first, Order[I].second,
                                    Order[I].first, Order[I].second);
      EXPECT_EQ(merged(Order[I].first, Order[I].second, Order[J].first,
                       Order[J].second),
                Expected);
      EXPECT_EQ(merged(Order[J].first, Order[J].second, Order[I].first,
                       Order[I].second),
                Expected);
    }
  // An exported copy counts as unsafe; one charged in the body is kept.
  EXPECT_EQ(merged(Mechanism::Exported, {}, Mechanism::None, {}), "none");
  EXPECT_EQ(merged(Mechanism::Exported, {}, Mechanism::Sanitizer, {}),
            "exported");
}

TEST(UnsafetyScoreMergeTest, ConditionalsSurviveOnlyIfEveryCopyHasThem) {
  ConditionalVerdict RefCounted{Mechanism::WebKitRefCounted};
  ConditionalVerdict Checked{Mechanism::WebKitChecked};
  EXPECT_EQ(merged(Mechanism::None, {RefCounted, Checked}, Mechanism::None,
                   {RefCounted}),
            "none?webkit-ref-counted");
  // A configuration in which each is decided by another mechanism: unsafe.
  EXPECT_EQ(merged(Mechanism::None, {RefCounted}, Mechanism::None, {Checked}),
            "none");
}

CallArgument known(unsigned Param, Mechanism Escape,
                   Mechanism Lifetime = Mechanism::None) {
  CallArgument A{Param};
  A.Escape = Escape;
  A.Lifetime = Lifetime;
  return A;
}

/// The entity of the file \p Path, numbered in the order of the paths: the
/// merged files are sorted by entity.
EntityId fileEntity(llvm::StringRef Path) {
  static EntityIdTable Ids;
  Ids.getId(EntityName("a.cpp", "", {}));
  return Ids.getId(EntityName(Path.str(), "", {}));
}

TEST(UnsafetyScoreSummaryMergeDeathTest, FileEntitiesWithDifferentPaths) {
  UnsafetyScoreEntitySummary A, B;
  A.FilePath = "/a.cpp";
  B.FilePath = "/b.cpp";
  EXPECT_DEATH(mergeSummaries(A, B),
               "one file entity has the paths '/a.cpp' and '/b.cpp' \\(a "
               "hash collision\\)");
  UnsafetyScoreEntitySummary C = A;
  mergeSummaries(C, A);
  EXPECT_EQ(C, A);
}

TEST(UnsafetyScoreSummaryMergeTest, ExportCountsKeepOneInEachSlot) {
  // The copies of a definition count the same exports; of copies that
  // differ, the larger count of each slot, whatever the order, then at most
  // one in each slot.
  UnsafetyScoreEntitySummary A, B;
  A.ExportedFor[0][ExportCounts::LifetimeOpaque] = 1;
  A.ExportedFor[0][ExportCounts::Cast] = 1;
  B.ExportedFor[0][ExportCounts::LifetimeArgument] = 1;
  B.ExportedFor[0][ExportCounts::Cast] = 2;
  B.ExportedFor[0][ExportCounts::Bounds] = 1;
  B.ExportedFor[ImplicitObjectParam][ExportCounts::EscapeInto] = 1;
  UnsafetyScoreEntitySummary AB = A, BA = B;
  mergeSummaries(AB, B);
  mergeSummaries(BA, A);
  EXPECT_EQ(AB, BA);
  ExportCounts Expected;
  Expected[ExportCounts::LifetimeArgument] = 1;
  Expected[ExportCounts::LifetimeOpaque] = 1;
  Expected[ExportCounts::Cast] = 1;
  Expected[ExportCounts::Bounds] = 1;
  EXPECT_EQ(AB.ExportedFor[0], Expected);
  EXPECT_EQ(AB.ExportedFor[ImplicitObjectParam][ExportCounts::EscapeInto], 1u);
  // Merging a copy again changes nothing.
  UnsafetyScoreEntitySummary Again = AB;
  mergeSummaries(Again, B);
  EXPECT_EQ(Again, AB);
}

TEST(UnsafetyScoreSummaryMergeTest, MergesDoNotDependOnTheOrder) {
  // Copies of an annotation differing only in the name of the parameter
  // (an ODR violation), and copies of an exported obligation differing in
  // how it is exported, merge to the same whatever the order.
  EntityIdTable Ids;
  UnsafetyScoreEntitySummary A, B;
  A.Files = B.Files = {Ids.getId(EntityName("@file", "", {}))};
  A.Definition.emplace();
  B.Definition.emplace();
  CheckedAnnotation Bound{AnnotationKind::LifetimeBound, 0};
  Bound.ParamName = "p";
  A.Definition->Annotations.push_back(Bound);
  Bound.ParamName = "q";
  B.Definition->Annotations.push_back(Bound);
  Obligation O{ObligationCategory::Escape, 0, 1, 1};
  O.By = Mechanism::Exported;
  O.Param = ImplicitObjectParam;
  O.Export = ExportKind::Into;
  A.Obligations.push_back(O);
  O.Export = ExportKind::Argument;
  B.Obligations.push_back(O);
  UnsafetyScoreEntitySummary AB = A, BA = B;
  mergeSummaries(AB, B);
  mergeSummaries(BA, A);
  EXPECT_EQ(AB, BA);
  EXPECT_EQ(AB.Definition->Annotations.front().ParamName, "p");
  EXPECT_EQ(AB.Obligations.front().Export, ExportKind::Opaque);
}

TEST(UnsafetyScoreSummaryMergeTest, CapKeepsOneInEachSlot) {
  ExportCounts Row;
  Row[ExportCounts::LifetimeArgument] = 3;
  Row[ExportCounts::LifetimeOpaque] = 2;
  Row[ExportCounts::Cast] = 5;
  Row[ExportCounts::EscapeOpaque] = 2;
  Row[ExportCounts::EscapeInto] = 4;
  Row.capPerSlot();
  // The slots of a category are kept apart: a call may decide the Argument
  // one, not the Opaque one.
  ExportCounts Expected;
  Expected[ExportCounts::LifetimeArgument] = 1;
  Expected[ExportCounts::LifetimeOpaque] = 1;
  Expected[ExportCounts::Cast] = 1;
  Expected[ExportCounts::EscapeOpaque] = 1;
  Expected[ExportCounts::EscapeInto] = 1;
  EXPECT_EQ(Row, Expected);
}

TEST(UnsafetyScoreSummaryMergeTest, CopiesInSeveralFilesKeepEveryCandidate) {
  // The copies of an inline function from x.h (defined on line 1) and y.h
  // (line 3, an ODR violation), whose file entities the linker numbers in
  // the order it sees them: x first, or y first. Whatever the numbering and
  // the order of the merges, the merged summary keeps where each copy is,
  // for the whole-program step to take the first by path.
  for (bool XFirst : {true, false}) {
    EntityIdTable Ids;
    EntityId First = Ids.getId(EntityName("first", "", {}));
    EntityId Second = Ids.getId(EntityName("second", "", {}));
    EntityId X = XFirst ? First : Second, Y = XFirst ? Second : First;
    auto Copy = [](EntityId File, unsigned Line) {
      UnsafetyScoreEntitySummary S;
      S.Files = {File};
      S.Definition = FunctionDefinition();
      S.Definition->setLocation({0, Line, 5, 0});
      S.Definition->Annotations = {CheckedAnnotation()};
      S.OwnerInvariant = DeclarationLocation{0, Line, 8, 0};
      return S;
    };
    UnsafetyScoreEntitySummary A = Copy(X, 1), B = Copy(Y, 3);
    UnsafetyScoreEntitySummary AB = A, BA = B;
    mergeSummaries(AB, B);
    mergeSummaries(BA, A);
    EXPECT_EQ(AB, BA);
    // The first file by entity, the other one as a candidate.
    ASSERT_EQ(AB.Files,
              (std::vector<EntityId>{std::min(X, Y), std::max(X, Y)}));
    unsigned XIndex = X < Y ? 0 : 1;
    std::map<unsigned, unsigned> LineOf{{XIndex, 1}, {1 - XIndex, 3}};
    EXPECT_EQ(AB.Definition->getLocation(),
              (DeclarationLocation{0, LineOf[0], 5, 0}));
    EXPECT_EQ(AB.Definition->Elsewhere,
              (std::vector<DeclarationLocation>{{1, LineOf[1], 5, 0}}));
    EXPECT_EQ(AB.OwnerInvariantElsewhere,
              (std::vector<DeclarationLocation>{{1, LineOf[1], 8, 0}}));
    // Merging a copy again changes nothing; an earlier copy in a file the
    // summary has replaces the location in that file.
    UnsafetyScoreEntitySummary Again = AB;
    mergeSummaries(Again, A);
    EXPECT_EQ(Again, AB);
    mergeSummaries(Again, Copy(X, 0));
    EXPECT_EQ(XIndex == 0 ? Again.Definition->getLocation()
                          : Again.Definition->Elsewhere[0],
              (DeclarationLocation{XIndex, 0, 5, 0}));
  }
}

CallArgument forwards(unsigned Param, unsigned From) {
  CallArgument A{Param};
  A.Forwards = From;
  return A;
}

TEST(UnsafetyScoreSummaryMergeTest, UnionWithTheWorseCopy) {
  constexpr auto Null = ObligationCategory::Null;
  constexpr auto Overflow = ObligationCategory::Overflow;
  EntityIdTable Ids;
  EntityId G = Ids.getId(EntityName("g", "", {}));
  EntityId H = Ids.getId(EntityName("h", "", {}));
  UnsafetyScoreEntitySummary A, B;
  A.Files = {fileEntity("b.h"), fileEntity("a.cpp")};
  B.Files = {fileEntity("a.cpp")};
  // Trapped in A only.
  A.Obligations.push_back({Null, 0, 3, 5});
  A.Obligations.back().By = Mechanism::Sanitizer;
  B.Obligations.push_back({Null, 1, 3, 5});
  B.Files = {fileEntity("a.cpp"), fileEntity("b.h")};
  // In A only, in another file.
  A.Obligations.push_back({Overflow, 1, 7, 1});
  // The same call, knowing less in B; a call only B makes.
  CallSite Call{CallKind::Direct, G, 1, 4, 2};
  Call.Arguments = {
      known(0, Mechanism::StaticStorage, Mechanism::LifetimeSafety),
      forwards(1, 0)};
  A.Calls.push_back(Call);
  Call.File = 0;
  Call.Arguments = {known(0, Mechanism::StaticStorage), forwards(1, 1)};
  B.Calls.push_back(Call);
  B.Calls.push_back({CallKind::Direct, H, 0, 5, 2});
  A.AddressTaken = {H};
  B.AddressTaken = {G};

  UnsafetyScoreEntitySummary AB = A, BA = B;
  mergeSummaries(AB, B);
  mergeSummaries(BA, A);
  // The result does not depend on the order.
  EXPECT_EQ(AB, BA);

  EXPECT_EQ(AB.Files,
            (std::vector<EntityId>{fileEntity("a.cpp"), fileEntity("b.h")}));
  ASSERT_EQ(AB.Obligations.size(), 2u);
  EXPECT_EQ(AB.Obligations[0].Category, Overflow);
  EXPECT_EQ(AB.Obligations[0].File, 0u);
  EXPECT_EQ(AB.Obligations[1].Category, Null);
  EXPECT_EQ(AB.Obligations[1].File, 1u);
  EXPECT_EQ(AB.Obligations[1].By, Mechanism::None);
  ASSERT_EQ(AB.Calls.size(), 2u);
  EXPECT_EQ(AB.Calls[0].Callee, G);
  EXPECT_EQ(AB.Calls[1].Callee, H);
  // What both copies know; the copies forward different parameters.
  ASSERT_EQ(AB.Calls[0].Arguments.size(), 1u);
  EXPECT_EQ(AB.Calls[0].Arguments[0].Escape, Mechanism::StaticStorage);
  EXPECT_EQ(AB.Calls[0].Arguments[0].Lifetime, Mechanism::None);
  EXPECT_EQ(AB.AddressTaken,
            (std::vector<EntityId>{std::min(G, H), std::max(G, H)}));
}

TEST(UnsafetyScoreSummaryMergeTest, ExportedCopies) {
  constexpr auto Lifetime = ObligationCategory::Lifetime;
  UnsafetyScoreEntitySummary A, B;
  A.Files = B.Files = {fileEntity("a.cpp")};
  Obligation O{Lifetime, 0, 2, 1};
  O.By = Mechanism::Exported;
  O.Param = 0;
  A.Obligations.push_back(O);
  O.Export = ExportKind::Opaque;
  B.Obligations.push_back(O);
  mergeSummaries(A, B);
  ASSERT_EQ(A.Obligations.size(), 1u);
  EXPECT_EQ(A.Obligations[0].Export, ExportKind::Opaque);
  EXPECT_EQ(A.Obligations[0].Param, 0u);
}

TEST(UnsafetyScoreSummaryMergeTest, ExportedIntoTrapped) {
  // Trapped in a translation unit built with a sanitizer, exported in
  // another: the export, with its parameter, in either order.
  constexpr auto Lifetime = ObligationCategory::Lifetime;
  UnsafetyScoreEntitySummary A, B;
  A.Files = B.Files = {fileEntity("a.cpp")};
  Obligation O{Lifetime, 0, 2, 1};
  O.By = Mechanism::Sanitizer;
  A.Obligations.push_back(O);
  O.By = Mechanism::Exported;
  O.Param = 1;
  B.Obligations.push_back(O);
  UnsafetyScoreEntitySummary AB = A, BA = B;
  mergeSummaries(AB, B);
  mergeSummaries(BA, A);
  EXPECT_EQ(AB, BA);
  ASSERT_EQ(AB.Obligations.size(), 1u);
  EXPECT_EQ(AB.Obligations[0].By, Mechanism::Exported);
  EXPECT_EQ(AB.Obligations[0].Param, 1u);
}

TEST(UnsafetyScoreSummaryMergeTest, CallsMergeCommutatively) {
  EntityIdTable Ids;
  EntityId G = Ids.getId(EntityName("g", "", {}));
  UnsafetyScoreEntitySummary A, B;
  A.Files = B.Files = {fileEntity("a.cpp")};
  CallSite Call{CallKind::Direct, G, 0, 4, 2};
  Call.Arguments = {known(0, Mechanism::StaticStorage)};
  A.Calls.push_back(Call);
  Call.Kind = CallKind::Virtual;
  Call.Arguments = {known(0, Mechanism::StaticStorage), forwards(2, 0)};
  B.Calls.push_back(Call);
  UnsafetyScoreEntitySummary AB = A, BA = B;
  mergeSummaries(AB, B);
  mergeSummaries(BA, A);
  EXPECT_EQ(AB, BA);
  ASSERT_EQ(AB.Calls.size(), 1u);
  EXPECT_EQ(AB.Calls[0].Kind, CallKind::Virtual);
  ASSERT_EQ(AB.Calls[0].Arguments.size(), 1u);
  EXPECT_EQ(AB.Calls[0].Arguments[0].Escape, Mechanism::StaticStorage);
}

TEST(UnsafetyScoreSummaryMergeTest, UnknownArgumentsKeepTheMoreSevere) {
  EntityIdTable Ids;
  EntityId G = Ids.getId(EntityName("g", "", {}));
  UnsafetyScoreEntitySummary A, B;
  A.Files = B.Files = {fileEntity("a.cpp")};
  CallSite Call{CallKind::Direct, G, 0, 4, 2};
  CallArgument Arg{0};
  Arg.IfUnknown = UnknownArgument::Reference;
  Call.Arguments = {Arg};
  A.Calls.push_back(Call);
  Call.Arguments[0].IfUnknown = UnknownArgument::Pointer;
  B.Calls.push_back(Call);
  UnsafetyScoreEntitySummary AB = A, BA = B;
  mergeSummaries(AB, B);
  mergeSummaries(BA, A);
  EXPECT_EQ(AB, BA);
  ASSERT_EQ(AB.Calls[0].Arguments.size(), 1u);
  EXPECT_EQ(AB.Calls[0].Arguments[0].IfUnknown, UnknownArgument::Pointer);
}

TEST(UnsafetyScoreSummaryMergeTest, VouchedOnlyIfEveryCopyIs) {
  UnsafetyScoreEntitySummary A, B;
  A.Files = B.Files = {fileEntity("a.h")};
  A.Definition = B.Definition = FunctionDefinition();
  A.Definition->LifetimeVouched = true;
  UnsafetyScoreEntitySummary AB = A, BA = B, AA = A;
  mergeSummaries(AB, B);
  mergeSummaries(BA, A);
  mergeSummaries(AA, A);
  EXPECT_EQ(AB, BA);
  EXPECT_FALSE(AB.Definition->LifetimeVouched);
  EXPECT_TRUE(AA.Definition->LifetimeVouched);
}

TEST(UnsafetyScoreSummaryMergeTest, LifetimeSafetyKeepsWhatWebKitDecides) {
  EntityIdTable Ids;
  EntityId G = Ids.getId(EntityName("g", "", {}));
  UnsafetyScoreEntitySummary A, B;
  A.Files = B.Files = {fileEntity("a.cpp")};
  CallSite Call{CallKind::Direct, G, 0, 4, 2};
  CallArgument Arg{0};
  Arg.Lifetime = Mechanism::LifetimeSafety;
  addConditionalVerdict(Arg.Conditional, Mechanism::WebKitRefCounted);
  addConditionalVerdict(Arg.Conditional, Mechanism::WebKitChecked);
  Call.Arguments = {Arg};
  A.Calls.push_back(Call);
  Call.Arguments[0].Conditional = {{Mechanism::WebKitChecked}};
  B.Calls.push_back(Call);
  UnsafetyScoreEntitySummary AB = A, BA = B;
  mergeSummaries(AB, B);
  mergeSummaries(BA, A);
  EXPECT_EQ(AB, BA);
  ASSERT_EQ(AB.Calls[0].Arguments.size(), 1u);
  EXPECT_EQ(AB.Calls[0].Arguments[0].Lifetime, Mechanism::LifetimeSafety);
  ASSERT_EQ(AB.Calls[0].Arguments[0].Conditional.size(), 1u);
  EXPECT_EQ(AB.Calls[0].Arguments[0].Conditional[0].By,
            Mechanism::WebKitChecked);
}

TEST(UnsafetyScoreSummaryMergeTest, OpaqueCopiesTakeTheLowerParameter) {
  constexpr auto Lifetime = ObligationCategory::Lifetime;
  UnsafetyScoreEntitySummary A, B;
  A.Files = B.Files = {fileEntity("a.cpp")};
  Obligation O{Lifetime, 0, 2, 1};
  O.By = Mechanism::Exported;
  O.Param = 2;
  A.Obligations.push_back(O);
  O.Export = ExportKind::Opaque;
  O.Param = 1;
  B.Obligations.push_back(O);
  UnsafetyScoreEntitySummary AB = A, BA = B;
  mergeSummaries(AB, B);
  mergeSummaries(BA, A);
  EXPECT_EQ(AB, BA);
  ASSERT_EQ(AB.Obligations.size(), 1u);
  EXPECT_EQ(AB.Obligations[0].Export, ExportKind::Opaque);
  EXPECT_EQ(AB.Obligations[0].Param, 1u);
}

/// \returns how many of \p Obligations are of the category \p Category.
size_t countOf(const std::vector<std::string> &Obligations,
               StringRef Category) {
  return llvm::count_if(Obligations, [&](const std::string &O) {
    return StringRef(O).starts_with((Category + "@").str());
  });
}

TEST_F(UnsafetyScoreExtractorTest, CastsAwayQualifiersOfArrays) {
  extract(R"cpp(
int arrays(const int (*cp)[4], const int (&ca)[4]) {
  int (*a)[4] = const_cast<int (*)[4]>(cp);
  int (&b)[4] = const_cast<int (&)[4]>(ca);
  return (*a)[0] + b[0];
}
)cpp");
  EXPECT_EQ(countOf(obligationsOf("arrays"), "cast"), 2u);
}

TEST_F(UnsafetyScoreExtractorTest, AliasingRules) {
  extract(R"cpp(
namespace std { enum class byte : unsigned char {}; }
long long *distinctTypes(long *p) { return reinterpret_cast<long long *>(p); }
unsigned *signedness(int *p) { return reinterpret_cast<unsigned *>(p); }
signed char *signedChar(float *p) {
  return reinterpret_cast<signed char *>(p);
}
unsigned char *unsignedChar(float *p) {
  return reinterpret_cast<unsigned char *>(p);
}
std::byte *bytes(float *p) { return reinterpret_cast<std::byte *>(p); }
char32_t *characters(unsigned *p) { return reinterpret_cast<char32_t *>(p); }
int *bitCastPointer(unsigned long v) { return __builtin_bit_cast(int *, v); }
float bitCastFloat(int v) { return __builtin_bit_cast(float, v); }
)cpp");
  // Only `char`, `unsigned char` and `std::byte` may access any object, and
  // the signed and unsigned variants of a type each other.
  EXPECT_EQ(countOf(obligationsOf("distinctTypes"), "cast"), 1u);
  EXPECT_EQ(countOf(obligationsOf("signedness"), "cast"), 0u);
  EXPECT_EQ(countOf(obligationsOf("signedChar"), "cast"), 1u);
  EXPECT_EQ(countOf(obligationsOf("unsignedChar"), "cast"), 0u);
  EXPECT_EQ(countOf(obligationsOf("bytes"), "cast"), 0u);
  EXPECT_EQ(countOf(obligationsOf("characters"), "cast"), 1u);
  // A bit cast may make a pointer, but any bits are a float.
  EXPECT_EQ(countOf(obligationsOf("bitCastPointer"), "cast"), 1u);
  EXPECT_EQ(countOf(obligationsOf("bitCastFloat"), "cast"), 0u);
}

// Types of the same representation: integer types but `bool`, enumerations
// with a fixed type, and structures wrapping one; same size and alignment.
constexpr StringRef SameRepresentationCode = R"cpp(
struct Latin1 {
  unsigned char value;
  Latin1() = default;
  constexpr Latin1(int v) : value(v) {}
};
struct Pair { unsigned char a, b; };
struct alignas(2) Padded { unsigned char value; };
enum Fixed : unsigned short {};
enum Unfixed { A, B };
const unsigned short *utf16(const char16_t *p) {
  return reinterpret_cast<const unsigned short *>(p);
}
const char16_t *fromUtf16(const unsigned short *p) {
  return reinterpret_cast<const char16_t *>(p);
}
long long *distinctTypes(long *p) { return reinterpret_cast<long long *>(p); }
unsigned short *fixedEnum(Fixed *p) {
  return reinterpret_cast<unsigned short *>(p);
}
unsigned short &reference(char16_t &c) {
  return reinterpret_cast<unsigned short &>(c);
}
const unsigned short *bitCast(const char16_t *p) {
  return __builtin_bit_cast(const unsigned short *, p);
}
const Latin1 *toLatin1(const char *p) {
  return reinterpret_cast<const Latin1 *>(p);
}
const Latin1 *fromChar8(const char8_t *p) {
  return reinterpret_cast<const Latin1 *>(p);
}
const char8_t *toChar8(const unsigned char *p) {
  return reinterpret_cast<const char8_t *>(p);
}
const unsigned char *bitCastLatin1(const Latin1 *p) {
  return __builtin_bit_cast(const unsigned char *, p);
}
char &referenceChar(int &i) { return reinterpret_cast<char &>(i); }
int *identity(int *p) { return __builtin_bit_cast(int *, p); }
bool identityBool(bool b) { return __builtin_bit_cast(bool, b); }
unsigned *unfixedEnum(Unfixed *p) { return reinterpret_cast<unsigned *>(p); }
bool *toBool(unsigned char *p) { return reinterpret_cast<bool *>(p); }
unsigned short *differentSize(unsigned *p) {
  return reinterpret_cast<unsigned short *>(p);
}
float *toFloat(unsigned *p) { return reinterpret_cast<float *>(p); }
unsigned *fromFloat(float *p) { return reinterpret_cast<unsigned *>(p); }
unsigned short *fromPair(Pair *p) {
  return reinterpret_cast<unsigned short *>(p);
}
unsigned short *fromPadded(Padded *p) {
  return reinterpret_cast<unsigned short *>(p);
}
unsigned char *bitCastAwayConst(const Latin1 *p) {
  return __builtin_bit_cast(unsigned char *, p);
}
struct Byte { unsigned char value; };
struct U16 { unsigned short value; };
enum Small : unsigned char {};
enum Flag : bool {};
Byte *wrapperToWrapper(Latin1 *p) { return reinterpret_cast<Byte *>(p); }
Small *wrapperToEnum(Latin1 *p) { return reinterpret_cast<Small *>(p); }
U16 *toU16(unsigned short *p) { return reinterpret_cast<U16 *>(p); }
short *fromU16(U16 *p) { return reinterpret_cast<short *>(p); }
Flag *toFlag(unsigned char *p) { return reinterpret_cast<Flag *>(p); }
Flag *toFlagFromChar(char *p) { return reinterpret_cast<Flag *>(p); }
int *fromAtomic(_Atomic(int) *p) { return reinterpret_cast<int *>(p); }
unsigned short **twoLevels(char16_t **p) {
  return reinterpret_cast<unsigned short **>(p);
}
using FnU = void (*)(unsigned);
using FnI = void (*)(int);
FnU functionPointer(FnI f) { return reinterpret_cast<FnU>(f); }
)cpp";

TEST_F(UnsafetyScoreExtractorTest, SameRepresentationUnderStrictAliasing) {
  extract(SameRepresentationCode);
  // Distinct integer types (neither a character type nor a signed or unsigned
  // variant of the other) may not alias, even of the same representation.
  // A structure is accessed as itself: not as another structure, and through
  // a character member, only as a character type (clang's struct-path TBAA).
  // An object read through a character type is not one: reading it as
  // another type would launder E1 * to E2 * through char *.
  for (StringRef F : {"utf16", "fromUtf16", "distinctTypes", "fixedEnum",
                      "reference", "bitCast", "fromChar8", "wrapperToWrapper",
                      "wrapperToEnum", "toLatin1", "toChar8"})
    EXPECT_EQ(countOf(obligationsOf(F), "cast"), 1u) << F.str();
  // A character type may read any object: what a structure wraps is accessed.
  for (StringRef F : {"bitCastLatin1", "referenceChar", "identity",
                      "identityBool", "toU16", "fromU16"})
    EXPECT_EQ(countOf(obligationsOf(F), "cast"), 0u) << F.str();
  // Not the same representation, or removing const.
  for (StringRef F :
       {"unfixedEnum", "toBool", "differentSize", "toFloat", "fromFloat",
        "fromPair", "fromPadded", "bitCastAwayConst", "toFlag",
        "toFlagFromChar", "fromAtomic", "twoLevels", "functionPointer"})
    EXPECT_EQ(countOf(obligationsOf(F), "cast"), 1u) << F.str();
  const TranslationUnitFacts *TU = translationUnitFacts();
  ASSERT_TRUE(TU);
  EXPECT_FALSE(TU->RelaxedAliasing);
}

TEST_F(UnsafetyScoreExtractorTest, SameRepresentationWithoutStrictAliasing) {
  // -fno-strict-aliasing drops the aliasing rules: types of the same
  // representation view each other.
  CodeGenOpts.RelaxedAliasing = true;
  compiled();
  extract(SameRepresentationCode);
  for (StringRef F :
       {"utf16", "fromUtf16", "distinctTypes", "fixedEnum", "reference",
        "bitCast", "toLatin1", "fromChar8", "toChar8", "bitCastLatin1",
        "referenceChar", "identity", "identityBool", "wrapperToWrapper",
        "wrapperToEnum", "toU16", "fromU16"})
    EXPECT_EQ(countOf(obligationsOf(F), "cast"), 0u) << F.str();
  for (StringRef F :
       {"unfixedEnum", "toBool", "differentSize", "toFloat", "fromFloat",
        "fromPair", "fromPadded", "bitCastAwayConst", "toFlag",
        "toFlagFromChar", "fromAtomic", "twoLevels", "functionPointer"})
    EXPECT_EQ(countOf(obligationsOf(F), "cast"), 1u) << F.str();
  const TranslationUnitFacts *TU = translationUnitFacts();
  ASSERT_TRUE(TU);
  EXPECT_TRUE(TU->RelaxedAliasing);
}

TEST_F(UnsafetyScoreExtractorTest, QualifiersRestoredByTheEnclosingCast) {
  extract(R"cpp(
template <class T, class U> T *reinterpretSpan(U *p) {
  return reinterpret_cast<T *>(const_cast<__remove_const(U) *>(p));
}
const unsigned char *restored(const char8_t *p) {
  return reinterpret_cast<const unsigned char *>(const_cast<char8_t *>(p));
}
const int *restoredC(const int *p) { return (const int *)(int *)p; }
const unsigned char *viaTemplate(const char8_t *p) {
  return reinterpretSpan<const unsigned char>(p);
}
unsigned char *notRestored(const char8_t *p) {
  return reinterpret_cast<unsigned char *>(const_cast<char8_t *>(p));
}
const int *removedAgain(const int *const *pp) {
  return *(const int **)const_cast<int **>(pp);
}
struct Writer { Writer(int *p) : p(p) {} int *p; };
Writer construct(const int *p) { return Writer(const_cast<int *>(p)); }
Writer staticCast(const int *p) {
  return static_cast<Writer>(const_cast<int *>(p));
}
)cpp");
  EXPECT_EQ(countOf(obligationsOf("restored"), "cast"), 0u);
  EXPECT_EQ(countOf(obligationsOf("restoredC"), "cast"), 0u);
  EXPECT_EQ(countOf(obligationsOf("reinterpretSpan"), "cast"), 0u);
  EXPECT_EQ(countOf(obligationsOf("notRestored"), "cast"), 1u);
  // `const int **` does not restore the `const` of `int *const *`.
  EXPECT_EQ(countOf(obligationsOf("removedAgain"), "cast"), 1u);
  // An object constructed from the pointer may keep it.
  EXPECT_EQ(countOf(obligationsOf("construct"), "cast"), 1u);
  EXPECT_EQ(countOf(obligationsOf("staticCast"), "cast"), 1u);
}

/// \returns the Cast obligations among \p Obligations.
std::vector<std::string>
castsAmong(const std::vector<std::string> &Obligations) {
  std::vector<std::string> Result;
  for (const std::string &O : Obligations)
    if (StringRef(O).starts_with("cast@"))
      Result.push_back(O);
  return Result;
}

// The standard functions whose system bodies convert as unchecked casts do,
// out of sight of the score.
constexpr StringRef LibraryCastDecls = R"cpp(
# 1 "bit.h" 3
namespace std {
template <class To, class From>
constexpr To bit_cast(const From &f) noexcept {
  return __builtin_bit_cast(To, f);
}
template <class T> T *start_lifetime_as(void *p) noexcept {
  return static_cast<T *>(p);
}
template <class T>
T *start_lifetime_as_array(void *p, unsigned long) noexcept {
  return static_cast<T *>(p);
}
template <class T> struct shared_ptr {
  T *ptr;
  T *get() const { return ptr; }
};
template <class T, class U>
shared_ptr<T> static_pointer_cast(const shared_ptr<U> &r) {
  return {static_cast<T *>(r.get())};
}
template <class T, class U>
shared_ptr<T> dynamic_pointer_cast(const shared_ptr<U> &r) {
  return {dynamic_cast<T *>(r.get())};
}
template <class T, class U>
shared_ptr<T> reinterpret_pointer_cast(const shared_ptr<U> &r) {
  return {reinterpret_cast<T *>(r.get())};
}
template <class T, class U>
shared_ptr<T> const_pointer_cast(const shared_ptr<U> &r) {
  return {const_cast<T *>(r.get())};
}
}
# 37 "input.cc" 2)cpp";

TEST_F(UnsafetyScoreExtractorTest, LibraryBitCastsAreTheBuiltin) {
  extract((LibraryCastDecls + R"cpp(
struct S { int *p; };
int *builtin(void *vp) { return __builtin_bit_cast(int *, vp); }
int *library(void *vp) { return std::bit_cast<int *>(vp); }
template <class T> T *helper(void *p) { return std::bit_cast<T *>(p); }
int *viaHelper(void *vp) { return helper<int>(vp); }
float toFloat(int i) { return std::bit_cast<float>(i); }
S toS(long l) { return std::bit_cast<S>(l); }
int *local() { long l = 0; return std::bit_cast<int *>(l); }
long fromPointer(int *p) { return std::bit_cast<long>(p); }
)cpp")
              .str());
  // `std::bit_cast` costs what `__builtin_bit_cast`, its body, does: charged
  // if the result may have a trap representation, and exported if what it
  // converts depends on a parameter, inline or in a helper the call
  // forwards to.
  EXPECT_THAT(castsAmong(obligationsOf("builtin")),
              ElementsAre("cast@38:33=exported:0"));
  EXPECT_THAT(castsAmong(obligationsOf("library")),
              ElementsAre("cast@39:33=exported:0"));
  EXPECT_THAT(castsAmong(obligationsOf("helper")),
              ElementsAre("cast@40:48=exported:0"));
  EXPECT_THAT(castsAmong(obligationsOf("viaHelper")), IsEmpty());
  EXPECT_THAT(callsOf("viaHelper"),
              ElementsAre("direct:helper@41:35 0:forwards=0"));
  EXPECT_THAT(castsAmong(obligationsOf("toFloat")), IsEmpty());
  EXPECT_THAT(castsAmong(obligationsOf("toS")),
              ElementsAre("cast@43:24=opaque:0"));
  EXPECT_THAT(castsAmong(obligationsOf("local")), ElementsAre("cast@44:35"));
  EXPECT_THAT(castsAmong(obligationsOf("fromPointer")), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, LibraryBitCastsOfPointers) {
  extract((LibraryCastDecls + R"cpp(
int *sameType(int *p) { return std::bit_cast<int *>(p); }
const unsigned char *bytes(const char8_t *p) {
  return std::bit_cast<const unsigned char *>(p);
}
const unsigned short *utf16(const char16_t *p) {
  return std::bit_cast<const unsigned short *>(p);
}
unsigned char *awayConst(const char8_t *p) {
  return std::bit_cast<unsigned char *>(p);
}
)cpp")
              .str());
  // A bit cast between pointers is a pointer cast; to the same type, none.
  EXPECT_THAT(castsAmong(obligationsOf("sameType")), IsEmpty());
  EXPECT_THAT(castsAmong(obligationsOf("bytes")), IsEmpty());
  EXPECT_EQ(castsAmong(obligationsOf("utf16")).size(), 1u);
  EXPECT_EQ(castsAmong(obligationsOf("awayConst")).size(), 1u);
}

TEST_F(UnsafetyScoreExtractorTest, StartingLifetimesIsReinterpreting) {
  extract((LibraryCastDecls + R"cpp(
struct T { int i; };
T *start(void *p) { return std::start_lifetime_as<T>(p); }
T *startArray(char *p) { return std::start_lifetime_as_array<T>(p, 2); }
unsigned char *bytes(void *p) {
  return std::start_lifetime_as<unsigned char>(p);
}
T *typed(T *p) { return std::start_lifetime_as<T>(p); }
)cpp")
              .str());
  // As `reinterpret_cast<T *>(p)` of the pointer before it is converted to
  // `void *`.
  EXPECT_THAT(castsAmong(obligationsOf("start")),
              ElementsAre("cast@38:28=exported:0"));
  EXPECT_THAT(castsAmong(obligationsOf("startArray")),
              ElementsAre("cast@39:33=exported:0"));
  EXPECT_THAT(castsAmong(obligationsOf("bytes")), IsEmpty());
  EXPECT_THAT(castsAmong(obligationsOf("typed")), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, SharedPointerCastsAreTheirPointerCasts) {
  extract((LibraryCastDecls + R"cpp(
struct B { virtual ~B(); };
struct D : B {};
void casts(std::shared_ptr<B> b, std::shared_ptr<D> d, std::shared_ptr<void> v,
           std::shared_ptr<const int> ci, std::shared_ptr<int> i) {
  (void)std::static_pointer_cast<D>(b);
  (void)std::static_pointer_cast<B>(d);
  (void)std::static_pointer_cast<int>(v);
  (void)std::static_pointer_cast<unsigned char>(v);
  (void)std::dynamic_pointer_cast<D>(b);
  (void)std::reinterpret_pointer_cast<long>(i);
  (void)std::reinterpret_pointer_cast<unsigned>(i);
  (void)std::const_pointer_cast<int>(ci);
  (void)std::const_pointer_cast<const int>(i);
}
void local(B *p) {
  std::shared_ptr<B> b{p};
  (void)std::static_pointer_cast<D>(b);
}
)cpp")
              .str());
  // A downcast or a conversion from `void`, a reinterpretation between types
  // that may not alias, and casting away const are charged; an upcast, a
  // conversion to bytes, adding const and `dynamic_pointer_cast` are not.
  // The `shared_ptr` parameters are objects passed by value: opaque
  // exports; nothing at a call decides a cast.
  EXPECT_THAT(castsAmong(obligationsOf("casts")),
              ElementsAre("cast@41:9=opaque:0", "cast@43:9=opaque:2",
                          "cast@46:9=opaque:4", "cast@48:9=opaque:3"));
  EXPECT_THAT(castsAmong(obligationsOf("local")),
              ElementsAre("cast@53:9=opaque:0"));
}

TEST_F(UnsafetyScoreExtractorTest, LibraryCastsOfCodeThatIsNotSystemCode) {
  extract(R"cpp(
namespace std {
template <class To, class From> To bit_cast(const From &f) {
  return __builtin_bit_cast(To, f);
}
}
int *f(long l) { return std::bit_cast<int *>(l); }
)cpp");
  // The body of a standard function the project defines is scored; its
  // calls are not charged again.
  EXPECT_THAT(castsAmong(obligationsOf("f")), IsEmpty());
  EXPECT_EQ(countOf(obligationsOf("std::bit_cast"), "cast"), 1u);
}

TEST_F(UnsafetyScoreExtractorTest, BytesCopiedIntoAnotherType) {
  extract(R"cpp(
extern "C" void *memcpy(void *, const void *, unsigned long);
struct P { int *p; };
enum E { A };
void copies(int **pp, long *lp, char *bytes, void *vp, P *ps, int *ip,
            int **qq, E *e) {
  memcpy(pp, lp, 8);
  memcpy(pp, qq, 8);
  memcpy(pp, bytes, 8);
  memcpy(pp, vp, 8);
  memcpy(lp, pp, 8);
  memcpy(bytes, pp, 8);
  memcpy(vp, pp, 8);
  memcpy(ps, ps + 1, sizeof(P));
  memcpy((void *)pp, (char *)lp, 8);
  __builtin_memmove(ps, ip, 4);
  memcpy(e, lp, sizeof(E));
}
void arrays() {
  int *arr[2], *brr[2];
  memcpy(arr, brr, sizeof arr);
}
void local() {
  int *p;
  long l = 0;
  memcpy(&p, &l, sizeof p);
}
)cpp");
  // Copying bytes of another type (or of no known type) into an object with
  // values its bytes may not be is a bit cast; copying into bytes, or into
  // an object of the same type, is not. Of the casts of one parameter, the
  // first is exported.
  EXPECT_THAT(castsAmong(obligationsOf("copies")),
              ElementsAre("cast@7:3=exported:1", "cast@9:3=exported:2",
                          "cast@10:3=exported:3", "cast@15:3",
                          "cast@16:3=exported:5", "cast@17:3"));
  EXPECT_THAT(castsAmong(obligationsOf("arrays")), IsEmpty());
  EXPECT_THAT(castsAmong(obligationsOf("local")), ElementsAre("cast@26:3"));
}

TEST_F(UnsafetyScoreExtractorTest, BytesCopiedIntoDynamicClasses) {
  extract(R"cpp(
extern "C" void *memcpy(void *, const void *, unsigned long);
struct P { virtual int f(); int x; };
struct VB : virtual P { int y; };
struct Plain { int x; };
void copies(P *p, VB *v, Plain *q, const long *l) {
  memcpy(p, l, sizeof *p);
  memcpy(v, l, sizeof *v);
  memcpy(q, l, sizeof *q);
}
)cpp");
  // The bytes of a long are not a virtual table pointer.
  EXPECT_THAT(castsAmong(obligationsOf("copies")),
              ElementsAre("cast@7:3=exported:3", "cast@8:3"));
}

TEST_F(UnsafetyScoreExtractorTest, OnlyEnumerationsWithoutAFixedTypeTrap) {
  extract(R"cpp(
extern "C" void *memcpy(void *, const void *, unsigned long);



enum class Scoped { A };
enum Fixed : unsigned char { B };
enum Unfixed { C, D };
void casts(int i) {
  Scoped s;
  Fixed f;
  Unfixed u;
  memcpy(&s, &i, sizeof s);
  memcpy(&f, &i, sizeof f);
  memcpy(&u, &i, sizeof u);
  (void)__builtin_bit_cast(Scoped, i);
  (void)__builtin_bit_cast(Fixed, (unsigned char)i);
  (void)__builtin_bit_cast(Unfixed, i);
}
)cpp");
  // An enumeration with a fixed underlying type (every scoped one) has all
  // the values of that type; one without has only those its enumerators'
  // bits make.
  EXPECT_THAT(castsAmong(obligationsOf("casts")),
              ElementsAre("cast@15:3", "cast@18:9"));
}

TEST_F(UnsafetyScoreExtractorTest, EnumerationsInCHaveEveryValue) {
  AST = tooling::buildASTFromCodeWithArgs(R"c(
void *memcpy(void *, const void *, unsigned long);
enum E { A, B };
void copies(int i, long l) {
  enum E e;
  int *p;
  memcpy(&e, &i, sizeof e);
  memcpy(&p, &l, sizeof p);
}
)c",
                                          {"-std=c11"}, "input.c");
  ASSERT_TRUE(AST);
  auto Extractor =
      makeTUSummaryExtractor(UnsafetyScoreEntitySummary::Name.str(), Builder);
  Extractor->HandleTranslationUnit(AST->getASTContext());
  // An enumeration of C has the values of its compatible integer type.
  EXPECT_THAT(castsAmong(obligationsOf("copies")), ElementsAre("cast@8:3"));
}

TEST_F(UnsafetyScoreExtractorTest, OtherByteCopies) {
  extract(R"cpp(
extern "C" {
void *memccpy(void *, const void *, int, unsigned long);
void bcopy(const void *, void *, unsigned long);
}
void copies(long l) {
  int *p;
  __builtin_memcpy_inline(&p, &l, sizeof p);
  memccpy(&p, &l, 0, sizeof p);
  __builtin___memccpy_chk(&p, &l, 0, sizeof p, sizeof p);
  bcopy(&l, &p, sizeof p);
  __builtin_bcopy(&l, &p, sizeof p);
  bcopy(&p, &l, sizeof p);
}
)cpp");
  // `bcopy` copies its first argument into its second.
  EXPECT_THAT(castsAmong(obligationsOf("copies")),
              ElementsAre("cast@8:3", "cast@9:3", "cast@10:3", "cast@11:3",
                          "cast@12:3"));
}

TEST_F(UnsafetyScoreExtractorTest, BytesSetToValuesThatMayTrap) {
  extract(R"cpp(
extern "C" {
void *memset(void *, int, unsigned long);
void bzero(void *, unsigned long);
}
void sets(int c) {
  int *p;
  long l;
  memset(&p, 0, sizeof p);
  memset(&p, 0x100, sizeof p);
  bzero(&p, sizeof p);
  memset(&p, 0xff, sizeof p);
  memset(&p, c, sizeof p);
  __builtin_memset_inline(&p, 1, sizeof p);
  __builtin___memset_chk(&p, 1, sizeof p, sizeof p);
  memset(&l, 0xff, sizeof l);
}
)cpp");
  // Zero bytes are a null pointer; others may forge one. A byte the caller
  // passes is charged in the body: an `int` cannot carry a pointer.
  EXPECT_THAT(castsAmong(obligationsOf("sets")),
              ElementsAre("cast@12:3", "cast@13:3", "cast@14:3", "cast@15:3"));
}

TEST_F(UnsafetyScoreExtractorTest, ImplicitCastsFromVoidPointerInC) {
  AST = tooling::buildASTFromCodeWithArgs(R"c(
int *fromVoid(void *p) { return p; }
void *toVoid(int *p) { return p; }
)c",
                                          {"-std=c11"}, "input.c");
  ASSERT_TRUE(AST);
  auto Extractor =
      makeTUSummaryExtractor(UnsafetyScoreEntitySummary::Name.str(), Builder);
  Extractor->HandleTranslationUnit(AST->getASTContext());
  EXPECT_EQ(countOf(obligationsOf("fromVoid"), "cast"), 1u);
  EXPECT_EQ(countOf(obligationsOf("toVoid"), "cast"), 0u);
}

TEST_F(UnsafetyScoreExtractorTest, DivisionBySignedEnumeration) {
  extract(R"cpp(
enum E : int { Neg = -1 };
int divide(int a, E e) { return a / e; }
)cpp");
  // INT_MIN / Neg overflows.
  EXPECT_EQ(countOf(obligationsOf("divide"), "overflow"), 1u);
}

TEST_F(UnsafetyScoreExtractorTest, WeakObjectsMayBeNull) {
  extract(R"cpp(
extern int wa[4] __attribute__((weak));
struct S { int x; int a[4]; };
extern S ws __attribute__((weak));
int weakArray() { return wa[1]; }
int weakMembers() {
  int *p = &ws.x;
  int *q = ws.a;
  return *p + *q;
}
)cpp");
  EXPECT_EQ(countOf(obligationsOf("weakArray"), "null"), 1u);
  for (const std::string &O : obligationsOf("weakMembers"))
    EXPECT_THAT(O, testing::Not(testing::HasSubstr("known-non-null")));
  EXPECT_EQ(countOf(obligationsOf("weakMembers"), "null"), 2u);
}

TEST_F(UnsafetyScoreExtractorTest, NullChecksAfterCatch) {
  extract(R"cpp(
void mayThrow();
int caught(int *p) {
  try {
    mayThrow();
    if (!p)
      return 0;
  } catch (...) {
  }
  return *p;
}
)cpp",
          {"-std=c++20", "-fexceptions", "-fcxx-exceptions"});
  // An exception may be caught before the check.
  for (const std::string &O : obligationsOf("caught"))
    EXPECT_THAT(O, testing::Not(testing::HasSubstr("known-non-null")));
}

TEST_F(UnsafetyScoreExtractorTest, WritesToParametersThroughOtherExpressions) {
  extract(R"cpp(
int conditional(int *p, int *q, bool c) { (c ? p : q) = nullptr; return *p; }
int comma(int *p) { (0, p) = nullptr; return *p; }
int reference(int *p) { int *&r = (p = p); r = nullptr; return *p; }
int address(int *p) { int **pp = &(++p); *pp = nullptr; return *p; }
)cpp");
  // `p` may not be what the caller passed.
  for (const char *Name : {"conditional", "comma", "reference", "address"})
    for (const std::string &O : lifetimes(obligationsOf(Name)))
      EXPECT_THAT(O, testing::Not(testing::HasSubstr("exported"))) << Name;
}

TEST_F(UnsafetyScoreExtractorTest, NoEscapeParametersOfIndirectCalls) {
  extract(R"cpp(
void calls(void (*fp)(__attribute__((noescape)) int *, int *), int *p) {
  fp(p, p);
}
)cpp",
          {"-std=c++20", "-Wlifetime-safety-noescape"});
  // `noescape` in the type of the callee is trusted unchecked, as that of
  // the parameter holding the pointer: the escape of the argument it is
  // given is decided by it, the rest forwarded. That the callee may end the
  // object it is given is the callee's own: the lifetime of what the call
  // passes is decided by what it passes.
  EXPECT_THAT(callsOf("calls"),
              ElementsAre("indirect@3:3 0:forwards=1 1:forwards=1"));
  EXPECT_THAT(unresolvedOf("calls"),
              ElementsAre("indirect:0=pointer,noescape", "indirect:1=pointer"));
  // A parameter is named, from its entity, by its function and index.
  EXPECT_THAT(trustsOf("calls"),
              ElementsAre("escape@3:3 calls::(parameter 0)@2:19"));
}

TEST_F(UnsafetyScoreExtractorTest, AnnotationsOutsideTheLinkUnit) {
  extract(R"cpp(
struct Pair { int *a; int *b; };
using Fn = void (*)(__attribute__((noescape)) Pair *);
struct S { Fn field; };
Fn get();
Fn arr[2];
int global;
void ext(__attribute__((noescape)) Pair *, __attribute__((noescape)) int *);
void calls(S s, S *ps, Pair *q) {
  Fn local = get();
  s.field(q);
  ps->field(q);
  (*local)(q);
  get()(q);
  arr[0](q);
  ext(q, &global);
}
)cpp",
          {"-std=c++20", "-fblocks"});
  // What holds the pointer called (a field, a local, through `*`) is trusted
  // for the annotation of its type; a pointer computed otherwise (a call
  // result, an array element) is not credited. What proves an escape
  // harmless (a pointer to static storage) is preferred to the annotation.
  EXPECT_THAT(ofCategory(obligationsOf("calls"), "escape"), IsEmpty());
  EXPECT_THAT(unresolvedOf("calls"),
              ElementsAre("indirect:0=pointer,noescape",
                          "indirect:0=pointer,noescape",
                          "indirect:0=pointer,noescape", "indirect:0=pointer",
                          "indirect:0=pointer", "ext:0=pointer,noescape",
                          "ext:1=pointer,live:static,static"));
  EXPECT_THAT(trustsOf("calls"), ElementsAre("escape@11:3 S::field@4:15",
                                             "escape@12:3 S::field@4:15",
                                             "escape@13:3 calls::local@10:6",
                                             "escape@16:3 ext@8:6"));
}

TEST_F(UnsafetyScoreExtractorTest, EscapesToGlobalsAndFields) {
  extract(R"cpp(
int *g;
const char *name;
struct S { int *m; void set(int *p) { m = p; } S(int *p) : m(p) {} };
void global(int *p) { g = p; }
void local(int *p) { int *l; l = p; S s{nullptr}; s.m = p; }
void literal() { name = "x"; g = nullptr; static int s; g = &s; }
void dangling() { int x; g = &x; }
void through(int **out, int *p) { *out = p; }
void staticLocal(int *p) { static int *keep = p; }
void heap(int *p) { int **h = new int *(p); }
)cpp");
  // Storing a parameter where it outlives the function is up to the callers
  // (Argument: what they pass decides it); a local's address is not.
  EXPECT_THAT(obligationsOf("global"), ElementsAre("escape@5:25=exported:0"));
  EXPECT_THAT(ofCategory(obligationsOf("local"), "escape"), IsEmpty());
  EXPECT_THAT(
      obligationsOf("literal"),
      ElementsAre("escape@7:23=static-storage", "escape@7:59=static-storage"));
  // The lifetime safety analysis reports the dangling global too.
  EXPECT_THAT(obligationsOf("dangling"),
              ElementsAre("escape@8:28", "lifetime@8:31"));
  EXPECT_THAT(ofCategory(obligationsOf("through"), "escape"),
              ElementsAre("escape@9:40=exported:1"));
  EXPECT_THAT(obligationsOf("staticLocal"),
              ElementsAre("escape@10:40=exported:0"));
  EXPECT_THAT(ofCategory(obligationsOf("heap"), "escape"),
              ElementsAre("escape@11:31=exported:0"));
  // A member function and a constructor store in an object that outlives
  // them.
  EXPECT_THAT(ofCategory(obligationsOf("S::set"), "escape"),
              ElementsAre("escape@4:41=into:this"));
  EXPECT_THAT(ofCategory(obligationsOf("S::S"), "escape"),
              ElementsAre("escape@4:60=into:this"));
}

TEST_F(UnsafetyScoreExtractorTest, EscapesOfObjectsHoldingPointers) {
  extract(R"cpp(
struct View { const char *data; int *more; };
View g;
void copy(View v) { g = v; }
void build(int *p) { g = View{"s", p}; }
)cpp");
  // A class holding pointers assigned is one escape, however many it holds:
  // what a by-value parameter holds is up to the callers, opaquely, and so is
  // a braced list one of whose elements is a parameter.
  EXPECT_THAT(obligationsOf("copy"), ElementsAre("escape@4:23=opaque:0"));
  EXPECT_THAT(ofCategory(obligationsOf("build"), "escape"),
              ElementsAre("escape@5:24"));
}

TEST_F(UnsafetyScoreExtractorTest, EscapesThroughLambdasInFunctions) {
  extract(R"cpp(
# 1 "system.h" 3
namespace std {
template <typename> class function;
template <typename R, typename... A> class function<R(A...)> {
  void *storage;
public:
  function();
  template <class F> function(F);
  template <class F> function &operator=(F &&);
  R operator()(A...) const;
};
} // namespace std
# 15 "input.cc"
std::function<void()> callback;
void capture(int *p) { callback = [p] { *p = 1; }; }
void byReference() { int x = 0; callback = [&x] { x = 1; }; }
void local(int *p) { std::function<void()> f; f = [p] { *p = 1; }; f(); }
std::function<void()> none = [] {};
struct W {
  std::function<void()> f;
  W(int *p) : f([p] { *p = 1; }) {}
};
)cpp");
  // The closure holds the pointer it captures: storing it in a global lets
  // it escape, up to the callers for a parameter, and never safe for a
  // local captured by reference.
  EXPECT_THAT(ofCategory(obligationsOf("capture"), "escape"),
              ElementsAre("escape@16:33=opaque:0"));
  EXPECT_THAT(ofCategory(obligationsOf("byReference"), "escape"),
              ElementsAre("escape@17:42"));
  EXPECT_THAT(ofCategory(obligationsOf("local"), "escape"), IsEmpty());
  // A `std::function` holds what it wraps: a closure capturing nothing
  // holds no pointer.
  EXPECT_THAT(ofCategory(obligationsOf("none"), "escape"), IsEmpty());
  EXPECT_THAT(ofCategory(obligationsOf("W::W"), "escape"),
              ElementsAre("escape@22:15=into:this"));
}

TEST_F(UnsafetyScoreExtractorTest, ReturnsAreNotEscapes) {
  extract(R"cpp(
int *id(int *p) { return p; }
int *local() { int x; return &x; }
)cpp");
  // The caller receives the pointer: it is charged where it uses it (a
  // call result is never proven alive) or stores it.
  EXPECT_THAT(obligationsOf("id"), IsEmpty());
  EXPECT_THAT(ofCategory(obligationsOf("local"), "escape"), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, NoEscapeParametersAreExported) {
  extract(R"cpp(
int *ext(int *);
int *g;
void keep(__attribute__((noescape)) int *p) { ext(p); }
void store(__attribute__((noescape)) int *p) { g = p; }
void call(int *q) { keep(q); }
)cpp");
  // The function promises its callers not to let it escape, which the
  // whole-program step only trusts, and then charges the function, if it is
  // checked: the extractor exports it as for any parameter, and records
  // whether it is trusted.
  EXPECT_THAT(unresolvedOf("keep"), ElementsAre("ext:0=pointer"));
  EXPECT_THAT(callsOf("keep"), ElementsAre("direct:ext@4:47 0:forwards=0"));
  EXPECT_THAT(annotationsOf("keep"), ElementsAre("noescape:0=disabled"));
  EXPECT_THAT(obligationsOf("store"), ElementsAre("escape@5:50=exported:0"));
  EXPECT_THAT(annotationsOf("store"), ElementsAre("noescape:0=disabled"));
}

TEST_F(UnsafetyScoreExtractorTest, NoEscapeIsCheckedByItsWarning) {
  extract(R"cpp(
int *g;
int *ext(int *);
void stores(__attribute__((noescape)) int *p) { g = p; }
void passes(__attribute__((noescape)) int *p) { ext(p); }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wlifetime-safety-noescape"
void ignored(__attribute__((noescape)) int *p) { ext(p); }
#pragma clang diagnostic pop
void several(int *a, __attribute__((noescape)) int *b,
             __attribute__((noescape)) int *c) { ext(b); g = c; }
template <class T> void tmpl(__attribute__((noescape)) T *p) { g = p; }
void callsTmpl(int *q) { tmpl(q); }
void unused(__attribute__((noescape)) int *p) { (void)*p; }
)cpp",
          {"-std=c++20", "-Wlifetime-safety-noescape"});
  // Enabled where the function and the parameter are: the warning fires for
  // a parameter stored in a global, not for one passed to a call (the
  // escape the score sees there is then charged in the body), nor for an
  // ignored one, whose warning is disabled where it would be emitted. Each
  // parameter is checked on its own; an instantiation is checked as Sema
  // analyzes it. A parameter no escape depends on, and that no call
  // forwards, has no annotation that would change anything.
  EXPECT_THAT(annotationsOf("stores"), ElementsAre("noescape:0=fired"));
  EXPECT_THAT(annotationsOf("passes"), ElementsAre("noescape:0=trusted"));
  EXPECT_THAT(annotationsOf("ignored"), ElementsAre("noescape:0=disabled"));
  EXPECT_THAT(annotationsOf("several"),
              ElementsAre("noescape:1=trusted", "noescape:2=fired"));
  EXPECT_THAT(annotationsOf("tmpl"), ElementsAre("noescape:0=fired"));
  EXPECT_THAT(annotationsOf("unused"), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, NonNullResultsAreTrusted) {
  extract(R"cpp(
int *_Nonnull declared();
int *attributed() __attribute__((returns_nonnull));
int *nullable();
int *_Nonnull (*fp)();
int use() { return *declared() + *attributed() + *nullable() + *fp(); }
)cpp");
  // What a callee declares it returns is trusted, whether or not the link
  // unit defines it (whose returns are converted then), and through a
  // pointer as well. Each call relying on it is one Null obligation the
  // declaration discharges, so that reports list it (unless the link unit
  // defines the callee where it declares it, FunctionDefinition::
  // NonNullReturn), or, through a pointer, naming what holds it.
  EXPECT_THAT(trustsOf("use"),
              UnorderedElementsAre("null@6:65 fp@5:17",
                                   "null@6:21 declared@2:15",
                                   "null@6:35 attributed@3:6"));
  EXPECT_THAT(ofCategory(obligationsOf("use"), "null"),
              UnorderedElementsAre("null@6:21=unchecked-annotation",
                                   "null@6:35=unchecked-annotation",
                                   "null@6:50",
                                   "null@6:65=unchecked-annotation"));
}

TEST_F(UnsafetyScoreExtractorTest, NoEscapeOfLargeFunctionsIsNotTrusted) {
  extract(R"cpp(
int *g;
int *ext(int *);
void big(__attribute__((noescape)) int *p, int n) {
  if (n) g = nullptr;
  if (n > 1) g = nullptr;
  ext(p);
}
)cpp",
          {"-std=c++20", "-Wlifetime-safety-noescape", "-Xclang",
           "-lifetime-safety-max-cfg-blocks=2"});
  // The analysis skips a function whose CFG is larger than its budget: the
  // warning is silent, but nothing checked the annotation.
  EXPECT_THAT(annotationsOf("big"), ElementsAre("noescape:0=not analyzed"));
}

TEST_F(UnsafetyScoreExtractorTest, ArgumentsOutlivingAnyStorage) {
  extract(R"cpp(
int global;
void set(int *p);
void setRef(int &r);
void setPtrRef(int *&r);
void calls(int *q) {
  set(&global);
  set(nullptr);
  set(q);
  setRef(global);
  int *l = &global;
  setPtrRef(l);
}
)cpp");
  // A pointer to static storage, or null, outlives where the callee stores
  // it; a pointer a reference designates may change.
  EXPECT_THAT(callsOf("calls"),
              ElementsAre("direct:set@7:3 0:live:static,static",
                          "direct:set@8:3 0:live:static,static",
                          "direct:set@9:3 0:forwards=0",
                          "direct:setRef@10:3 0:static",
                          "direct:setPtrRef@12:3"));
}

TEST_F(UnsafetyScoreExtractorTest, SystemCapturesEscape) {
  extract(R"cpp(
# 1 "system.h" 3
namespace std {
template <class T> struct vector {
  void push_back(const T &v [[clang::lifetime_capture_by(this)]]);
};
} // namespace std
# 9 "input.cc"
struct H {
  std::vector<int *> v;
  void add(int *p) { v.push_back(p); }
};
void local(int *p) { std::vector<int *> v; v.push_back(p); }
)cpp");
  // Captured by a member of `this`: it escapes; by a local container: not.
  EXPECT_THAT(ofCategory(obligationsOf("H::add"), "escape"),
              ElementsAre("escape@11:34=into:this"));
  EXPECT_THAT(ofCategory(obligationsOf("local"), "escape"), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, SystemFunctionsStoringWhatTheyAreGiven) {
  extract(R"cpp(
# 1 "system.h" 3
namespace std {
template <class T> struct vector {
  void push_back(const T &);
  template <class... A> void emplace_back(A &&...);
  T *find(const T &);
};
template <class T> struct atomic { void store(T); };
template <class T> void swap(T &, T &);
template <class T, class U> T exchange(T &, U &&);
template <class I, class O> O copy(I, I, O);
template <class C> struct basic_ostream {
  basic_ostream &operator<<(const void *);
};
template <class C> basic_ostream<C> &operator<<(basic_ostream<C> &, const C *);
extern basic_ostream<char> cout;
} // namespace std
extern "C" void *memcpy(void *, const void *, unsigned long);
void dispatch(void (^)(void));
void dispatchNow(__attribute__((noescape)) void (^)(void));
# 22 "input.cc"
int *unknown();
std::vector<int *> gv;
std::atomic<int *> ga;
int *g;
int *garr[2];
struct S { std::vector<int *> v; void add(int *p) { v.push_back(p); } };
void stores() { gv.push_back(unknown()); gv.emplace_back(unknown()); ga.store(unknown()); }
void lookup() { gv.find(unknown()); }
void local() { std::vector<int *> v; v.push_back(unknown()); }
void swaps() { int *p = unknown(); std::swap(g, p); std::exchange(g, unknown()); }
void copies() { int *p = unknown(); memcpy(&g, &p, sizeof p); std::copy(&p, &p + 1, garr); }
void ownCopies() { int *p = unknown(), *q = unknown(); std::swap(p, q); memcpy(&q, &p, sizeof p); }
void print(int *p) { std::cout << p << "x"; }
void blocks() { int x = 0; int *p = &x; dispatch(^{ (void)*p; }); dispatchNow(^{ (void)*p; }); }
)cpp",
          {"-std=c++20", "-fblocks"});
  // What a container of static storage duration is given escapes; a lookup
  // stores nothing. Only the holders of the standard library (containers,
  // smart pointers, `std::function`, `std::optional`, `std::any`) are
  // modeled: not an atomic, nor the free functions (`std::swap`,
  // `std::exchange`, the algorithms).
  EXPECT_THAT(ofCategory(obligationsOf("stores"), "escape"),
              ElementsAre("escape@29:30", "escape@29:58"));
  EXPECT_THAT(ofCategory(obligationsOf("lookup"), "escape"), IsEmpty());
  EXPECT_THAT(ofCategory(obligationsOf("local"), "escape"), IsEmpty());
  EXPECT_THAT(obligationsOf("S::add"), ElementsAre("escape@28:65=into:this"));
  EXPECT_THAT(ofCategory(obligationsOf("swaps"), "escape"), IsEmpty());
  // A byte copy into storage of static storage duration stores the pointers
  // the source holds.
  EXPECT_THAT(ofCategory(obligationsOf("copies"), "escape"),
              ElementsAre("escape@33:48"));
  EXPECT_THAT(ofCategory(obligationsOf("ownCopies"), "escape"), IsEmpty());
  // A stream holds nothing it prints.
  EXPECT_THAT(ofCategory(obligationsOf("print"), "escape"), IsEmpty());
  // A block a system function may call once it returns escapes, with what
  // it captures; one it declares `noescape` does not.
  EXPECT_THAT(ofCategory(obligationsOf("blocks"), "escape"),
              ElementsAre("escape@36:50"));
  EXPECT_THAT(unresolvedOf("blocks"), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, ConstantInitializersStoreStaticStorage) {
  extract(R"cpp(
struct S { int *a; int *b; };
int ga;
const char *names[] = {"a", "b"};
S zero{};
S both{&ga, &ga};
S *none = nullptr;
int *unknown();
S partial{unknown()};
void f(int *p) { static S s{p}; static S z{}; }
)cpp");
  // What a constant initializer stores only points to static storage; null
  // and zero store nothing, and an aggregate only what its elements store.
  EXPECT_THAT(obligationsOf("names"),
              ElementsAre("escape@4:13=static-storage"));
  EXPECT_THAT(obligationsOf("zero"), IsEmpty());
  EXPECT_THAT(obligationsOf("both"), ElementsAre("escape@6:3=static-storage"));
  EXPECT_THAT(obligationsOf("none"), IsEmpty());
  EXPECT_THAT(obligationsOf("partial"), ElementsAre("escape@9:3"));
  // The element is loaded from the parameter, which is what the caller
  // passed: what its escape is decides it.
  EXPECT_THAT(obligationsOf("f"), ElementsAre("escape@10:27=exported:0"));
}

TEST_F(UnsafetyScoreExtractorTest, CastsOfReferencesAndMemberPointers) {
  extract(R"cpp(
struct RefHolder { int &r; };
int forge(unsigned long a) { return __builtin_bit_cast(RefHolder, a).r; }
void bytes(RefHolder *d, const char *s) {
  __builtin_memcpy(d, s, sizeof(RefHolder));
  __builtin_memset(d, 0xff, sizeof(RefHolder));
}
struct Base { int a; };
struct Derived : Base { int b; };
int Derived::*up(int Base::*m) { return static_cast<int Derived::*>(m); }
int Base::*down(int Derived::*m) { return static_cast<int Base::*>(m); }
)cpp");
  // A reference may have values the bytes of another type are not.
  EXPECT_THAT(obligationsOf("forge"), ElementsAre("cast@3:37=opaque:0"));
  EXPECT_THAT(ofCategory(obligationsOf("bytes"), "cast"),
              ElementsAre("cast@5:3=exported:1", "cast@6:3"));
  // Converting to a member of a derived class is safe; to one of a base,
  // the member may not be there.
  EXPECT_THAT(obligationsOf("up"), IsEmpty());
  EXPECT_THAT(obligationsOf("down"), ElementsAre("cast@11:43=opaque:0"));
}

TEST_F(UnsafetyScoreExtractorTest, BracedListsAreSeenInTheirSemanticForm) {
  extract(R"cpp(
struct Evil { int *p; Evil(void *vp); };
struct Wrap { Evil e; };
void braced(void *vp) { Wrap w = {vp}; }
void designated(void *vp) { Wrap w = {.e = vp}; }
struct Box { int *p; };
int boxed(int *p) { Box b{p}; return *p; }
int listed(int *p, int *q) { int *a[2] = {p, q}; return *p; }
void kept(void *vp) { static Wrap gw = {vp}; }
Wrap *made(void *vp) { return new Wrap{vp}; }
void ranged(long v) { int *a[3] = {[0 ... 2] = (int *)v}; }
)cpp");
  // The constructor converting an element is called, as in `Evil e(vp)`.
  EXPECT_THAT(callsOf("braced"),
              ElementsAre("direct:Evil::Evil@4:35 0:forwards=0 this:own"));
  EXPECT_THAT(callsOf("designated"),
              ElementsAre("direct:Evil::Evil@5:44 0:forwards=0 this:own"));
  // Of a static or allocated aggregate, it is not the caller's own: what
  // the constructor stores in the element escapes.
  EXPECT_THAT(callsOf("kept"),
              ElementsAre("direct:Evil::Evil@9:41 0:forwards=0 this:static"));
  EXPECT_THAT(callsOf("made"),
              ElementsAre("direct:Evil::Evil@10:40 0:forwards=0"));
  // An element initializing a range of them is seen once.
  EXPECT_THAT(obligationsOf("ranged"), ElementsAre("cast@11:48=opaque:0"));
  // An element only loads the pointer: what the caller passes is still
  // what is dereferenced.
  EXPECT_THAT(ofCategory(obligationsOf("boxed"), "lifetime"),
              ElementsAre("lifetime@7:38=exported:0"));
  EXPECT_THAT(ofCategory(obligationsOf("listed"), "lifetime"),
              ElementsAre("lifetime@8:57=exported:0"));
}

TEST_F(UnsafetyScoreExtractorTest, ConstantAggregatesConvertTheirElements) {
  extract(R"cpp(
struct NN { int *_Nonnull p; };
constexpr NN nnAggregate = {nullptr};
constexpr int *_Nonnull nnScalar = nullptr;
constexpr NN nnBraced = NN{nullptr};
constexpr NN nnParens = (NN(nullptr));
struct O { NN n; };
struct Q { NN a, b; };
constexpr O nnNested{NN{nullptr}};
constexpr Q nnNestedParens(NN{nullptr}, NN(nullptr));
constexpr O nnNestedList = {{nullptr}};
constinit O nnNestedConstinit{NN(nullptr)};
O nnNestedDynamic{NN{nullptr}};
)cpp");
  // A constant initializer converts null to a pointer declared non-null as
  // any initializer does, in an aggregate too, however it is spelled.
  EXPECT_THAT(obligationsOf("nnAggregate"), ElementsAre("null@3:29"));
  EXPECT_THAT(obligationsOf("nnScalar"), ElementsAre("null@4:36"));
  EXPECT_THAT(obligationsOf("nnBraced"), ElementsAre("null@5:28"));
  EXPECT_THAT(obligationsOf("nnParens"), ElementsAre("null@6:29"));
  // In an aggregate nested in it too, as in one initialized at run time.
  EXPECT_THAT(obligationsOf("nnNested"), ElementsAre("null@9:25"));
  EXPECT_THAT(obligationsOf("nnNestedParens"),
              ElementsAre("null@10:31", "null@10:44"));
  EXPECT_THAT(obligationsOf("nnNestedList"), ElementsAre("null@11:30"));
  EXPECT_THAT(obligationsOf("nnNestedConstinit"), ElementsAre("null@12:34"));
  EXPECT_THAT(obligationsOf("nnNestedDynamic"), ElementsAre("null@13:22"));
}

TEST_F(UnsafetyScoreExtractorTest, ErasedLevelsStillEscape) {
  extract(R"cpp(
typedef unsigned long uintptr_t;
struct S { int *a; int *b; };
S *make();
int *unknown();
void *gv;
uintptr_t gi;
extern void (*callback)(void *);
void erased() { gv = make(); }
void passed() { callback(make()); }
void laundered() { gi = (uintptr_t)unknown(); }
)cpp");
  // A conversion to `void *` hides no escape; an integer a pointer is
  // converted to still holds it.
  EXPECT_THAT(obligationsOf("erased"), ElementsAre("escape@9:20"));
  EXPECT_THAT(unresolvedOf("passed"), ElementsAre("indirect:0=pointer"));
  EXPECT_THAT(obligationsOf("laundered"), ElementsAre("escape@11:23"));
}

TEST_F(UnsafetyScoreExtractorTest, StoresIntoTheObjectAreDecidedByItsCallers) {
  extract(R"cpp(
struct R {
  int *p;
  R(int *q) : p(q) {}
  R(const R &o) : p(o.p) {}
  R &operator=(const R &o) { p = o.p; return *this; }
  void reset() { p = nullptr; }
};
R global(nullptr);
void local(R &r) { R a = r; a = r; }
void stored(R &r) { static R s = r; global = r; R *h = new R(r); }
)cpp");
  // What a constructor or an assignment stores in its object is up to where
  // the object is; storing null lets nothing escape.
  EXPECT_THAT(obligationsOf("R::R"),
              testing::Contains("escape@4:15=into:this"));
  EXPECT_THAT(obligationsOf("R::operator="),
              testing::Contains("escape@6:32=into:this"));
  EXPECT_THAT(obligationsOf("R::reset"), IsEmpty());
  // An object of the caller's own decides it; one of static storage
  // duration, or on the heap, does not. The argument for `o`, for which the
  // callees carry nothing, is not recorded.
  EXPECT_THAT(callsOf("local"),
              ElementsAre("direct:R::R@10:26 this:own",
                          "direct:R::operator=@10:31 this:own"));
  EXPECT_THAT(callsOf("stored"),
              ElementsAre("direct:R::R@11:34", "direct:R::operator=@11:44",
                          "direct:R::R@11:60"));
}

TEST_F(UnsafetyScoreExtractorTest, CoroutineFramesKeepTheirParameters) {
  extract(R"cpp(
namespace std {
template <typename R, typename...> struct coroutine_traits {
  using promise_type = typename R::promise_type;
};
template <typename P = void> struct coroutine_handle {
  static coroutine_handle from_address(void *) noexcept;
};
template <> struct coroutine_handle<void> {
  template <typename P> coroutine_handle(coroutine_handle<P>) noexcept;
  static coroutine_handle from_address(void *) noexcept;
};
} // namespace std
struct Awaiter {
  bool await_ready() noexcept;
  void await_suspend(std::coroutine_handle<>) noexcept;
  void await_resume() noexcept;
};
struct Task {
  struct promise_type {
    Task get_return_object();
    Awaiter initial_suspend() noexcept;
    Awaiter final_suspend() noexcept;
    void return_void();
    void unhandled_exception();
  };
};
Task co(int *p, int n) { co_return; }
struct C { Task m(); };
Task C::m() { co_return; }
struct [[gsl::Owner]] Buf { char *d; };
Task owned(Buf b) { co_return; }
)cpp");
  // The frame keeps each parameter holding a pointer (its escape is up to
  // the callers), and `this`. An owner kept owns what it points to.
  EXPECT_THAT(obligationsOf("co"), ElementsAre("escape@28:14=exported:0"));
  EXPECT_THAT(obligationsOf("C::m"), ElementsAre("escape@30:9"));
  EXPECT_THAT(obligationsOf("owned"),
              ElementsAre("escape@32:16=owner-invariant"));
  EXPECT_THAT(ownerInvariantObligations(), ElementsAre("escape@32:16 Buf"));
}

TEST_F(UnsafetyScoreExtractorTest, ReturnedClosuresCapturingLocals) {
  extract(R"cpp(
auto dangling() { int x = 0; return [&x] { return x; }; }
auto implicit() { int x = 0; return [&] { return x; }; }
auto referee(int &r) { return [&r] { return r; }; }
auto copied() { int x = 0; return [x] { return x; }; }
)cpp");
  // A closure returned that refers to a local dangles, which the lifetime
  // safety analysis reports too.
  EXPECT_THAT(obligationsOf("dangling"),
              ElementsAre("escape@2:39", "lifetime@2:37"));
  EXPECT_THAT(obligationsOf("implicit"),
              ElementsAre("escape@3:38", "lifetime@3:37"));
  EXPECT_THAT(obligationsOf("referee"), IsEmpty());
  EXPECT_THAT(obligationsOf("copied"), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, BlocksEscapeWithWhatTheyCapture) {
  extract(R"cpp(
void (^gb)(void);
int *unknown();
void copies() { int *p = unknown(); gb = ^{ (void)*p; }; }
void shares() { __block int x = 0; gb = ^{ x++; }; }
void nothing() { gb = ^{}; }
)cpp",
          {"-std=c++20", "-fblocks"});
  // A block copying a pointer, or sharing a variable, is one escape.
  EXPECT_THAT(ofCategory(obligationsOf("copies"), "escape"),
              ElementsAre("escape@4:40"));
  EXPECT_THAT(ofCategory(obligationsOf("shares"), "escape"),
              ElementsAre("escape@5:39"));
  EXPECT_THAT(obligationsOf("nothing"), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, StaticStorageSeenThroughConversions) {
  extract(R"cpp(
struct Box { int *p; };
static Box G;
int opaque(void *vp);
int typed(Box *b);
int caller() { return opaque(&G) + typed(&G); }
consteval void *erased() { return &G; }
int immediate() { return opaque(erased()); }
struct S { int &r; };
void take(int *p);
void references() { int local = 0; static S gs{local}; take(&gs.r); }
alignas(Box) static char Bytes[sizeof(Box)];
int bytes() { return typed(reinterpret_cast<Box *>(Bytes)); }
struct Base {};
struct Derived : Base { int *q; };
static Base GB;
int down(Derived *d);
int derived() { return down(static_cast<Derived *>(&GB)); }
)cpp");
  // The static object holds pointers, whatever the type it is passed as:
  // what is reached through it may end.
  EXPECT_THAT(callsOf("caller"),
              ElementsAre("direct:opaque@6:23 0:live:static,static",
                          "direct:typed@6:36 0:live:static,static"));
  EXPECT_THAT(callsOf("immediate"),
              ElementsAre("direct:opaque@8:26 0:live:static,static"));
  // So does the type it is converted to: the callee may store pointers
  // there, or load those of a derived object.
  EXPECT_THAT(callsOf("bytes"),
              ElementsAre("direct:typed@13:22 0:live:static,static"));
  EXPECT_THAT(callsOf("derived"),
              ElementsAre("direct:down@18:24 0:live:static,static"));
  // Nor is what the pointers of a static object point to static storage.
  for (StringRef Caller : {"caller", "immediate", "bytes", "derived"})
    for (const CallSite &C : summaryOf(declNamed(Caller))->Calls)
      for (const CallArgument &A : C.Arguments)
        EXPECT_EQ(A.Opaque, Mechanism::None) << Caller.str();
  // A reference member designates what it is bound to: storing a local in
  // it escapes, and the local is not static storage.
  EXPECT_THAT(obligationsOf("references"), ElementsAre("escape@11:45"));
  EXPECT_THAT(callsOf("references"), ElementsAre("direct:take@11:56"));
}

TEST_F(UnsafetyScoreExtractorTest, IndirectArgumentsOfStaticStorage) {
  extract(R"cpp(
struct S { int *a; };
S gs;
extern void (*fp)(S *);
void f() { fp(&gs); fp(nullptr); }
)cpp");
  // An object of static storage duration is alive and outlives anything.
  // Null passes nothing.
  EXPECT_THAT(unresolvedOf("f"),
              ElementsAre("indirect:0=pointer,live:static,static"));
}

TEST_F(UnsafetyScoreExtractorTest, StoresIntoOwnStorage) {
  extract(R"cpp(
struct P { int *a; int *b; };
int *unknown();
void binding(P s) { auto [a, b] = s; a = unknown(); }
void capture(int *p) { auto l = [p]() mutable { p = unknown(); }; l(); }
void offset(int **pp) { *pp = *pp + 1; }
)cpp");
  // A by-value structured binding, a capture a lambda copies, are storage
  // of the function's own; a pointer offset from itself stores nothing new.
  EXPECT_THAT(ofCategory(obligationsOf("binding"), "escape"), IsEmpty());
  EXPECT_THAT(ofCategory(obligationsOf("operator()"), "escape"), IsEmpty());
  EXPECT_THAT(ofCategory(obligationsOf("offset"), "escape"), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, CallsOfFunctionsNotDefinedHere) {
  extract(R"cpp(
# 1 "system.h" 3
void sysfn(int *);
# 4 "input.cc"
struct S { int *a; };
int g;
void declared(int *, const S &, __attribute__((noescape)) int *);
void defined(int *p) {}
struct O { void m(int *); virtual void v(int *); };
void calls(int *q, O &o, O *po) {
  int x = 0;
  declared(q, S{&x}, &x);
  declared(&g, S{}, nullptr);
  defined(&x);
  sysfn(&x);
  o.m(&x);
  po->v(nullptr);
}
)cpp");
  // What the arguments of a callee the translation unit does not define
  // pass is recorded with the call, as for an indirect call, for the
  // whole-program step to charge if the link unit does not define it
  // either: a pointer, the object a reference designates (charged only its
  // escape), a pointer for a `noescape` parameter (whose escape the
  // annotation decides, trusted unchecked: the call is only charged if no
  // definition is in the link unit), the address of a global (alive and
  // outliving anything), the object of a member function (only its escape).
  // Nothing for a callee defined here (whose call, carrying nothing, is not
  // even recorded), nor for a system one, nor for null.
  EXPECT_THAT(unresolvedOf("calls"),
              ElementsAre("declared:0=pointer", "declared:1=reference",
                          "declared:2=pointer,noescape",
                          "declared:0=pointer,live:static,static",
                          "declared:1=reference", "O::m:0=pointer",
                          "O::m:this=reference", "O::v:this=reference"));
  EXPECT_THAT(callsOf("calls"),
              testing::Not(Contains(testing::StartsWith("direct:defined"))));
}

TEST_F(UnsafetyScoreExtractorTest, CallsThatCarryNothingAreDropped) {
  extract(R"cpp(
void declared(int *);
int exports(int *p) { return *p; }
int forwardsExport(int *p) { return exports(p); }
void nothing(int *p) {}
void forwardsNothing(int *p) { nothing(p); }
void cycleB(int *p);
void cycleA(int *p) { cycleB(p); }
void cycleB(int *p) { cycleA(p); }
void forwardsDeclared(int *p) { declared(p); }
void caller(int *q) {
  exports(q);
  forwardsExport(q);
  nothing(q);
  forwardsNothing(q);
  cycleA(q);
  forwardsDeclared(q);
}
)cpp");
  // A call of a function defined here is dropped unless the callee exports
  // something, or forwards a parameter to a call that carries something
  // (one of a callee not defined here among them), transitively.
  EXPECT_THAT(callsOf("caller"),
              ElementsAre("direct:exports@12:3 0:forwards=0",
                          "direct:forwardsExport@13:3 0:forwards=0",
                          "direct:forwardsDeclared@17:3 0:forwards=0"));
  EXPECT_THAT(callsOf("forwardsNothing"), IsEmpty());
  EXPECT_THAT(callsOf("cycleA"), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, ArgumentsCarryingNothingAreDropped) {
  extract(R"cpp(
int g;
int second(int *p, int *q) { return *q; }
int forwardsSecond(int *a, int *b) { return second(a, b); }
void caller(int *x, int *y) {
  second(x, y);
  forwardsSecond(x, y);
  second(&g, &g);
}
)cpp");
  // An argument for a parameter the callee (defined here) carries nothing
  // for is dropped, transitively; and what an argument forwarding nothing
  // knows about what the callee carries nothing of (`second` stores
  // nothing).
  EXPECT_THAT(callsOf("forwardsSecond"),
              ElementsAre("direct:second@4:45 1:forwards=1"));
  EXPECT_THAT(callsOf("caller"),
              ElementsAre("direct:second@6:3 1:forwards=1",
                          "direct:forwardsSecond@7:3 1:forwards=1",
                          "direct:second@8:3 1:live:static"));
}

TEST_F(UnsafetyScoreExtractorTest, DefinitionsDroppedCallsLeaveEmptyAreKept) {
  extract(R"cpp(
static void nothing(int *p) {}
static void forwardsNothing(int *p) { nothing(p); }
void kept(int *p) { forwardsNothing(p); }
)cpp");
  // A summary left empty by the calls dropped keeps its definition, and the
  // calls of it carry nothing.
  ASSERT_NE(summaryOf(declNamed("forwardsNothing")), nullptr);
  EXPECT_TRUE(summaryOf(declNamed("forwardsNothing"))->empty());
  EXPECT_THAT(callsOf("kept"), IsEmpty());
  ASSERT_NE(summaryOf(declNamed("kept")), nullptr);
  auto &Entities = getEntities(getIdTable(Summary));
  for (StringRef Name : {"nothing", "forwardsNothing", "kept"})
    EXPECT_TRUE(Entities.count(*getEntityName(declNamed(Name)))) << Name.str();
}

TEST_F(UnsafetyScoreExtractorTest, EmptyDefinitionTakesNoOtherSummary) {
  extract(R"cpp(
bool f(int *q) {
  auto a = [](int e) { return e != -1; };
  auto b = [q](int e) { return e == *q; };
  return a(1) && b(2);
}
)cpp");
  // The two call operators have one USR. The empty one, first, does not
  // take the entity from the one recording something.
  using namespace ast_matchers;
  std::vector<std::string> All;
  for (const auto &M : match(cxxMethodDecl(hasName("operator()")).bind("m"),
                             AST->getASTContext()))
    for (std::string &O : obligationsOf(M.getNodeAs<CXXMethodDecl>("m")))
      All.push_back(std::move(O));
  EXPECT_THAT(All, testing::Contains("null@4:37"));
}

TEST_F(UnsafetyScoreExtractorTest, OneEscapePerStore) {
  extract(R"cpp(
# 1 "system.h" 3
namespace std {
template <class T> struct vector { void push_back(T &&); };
template <class C> struct basic_string { void append(const C *); };
} // namespace std
# 7 "input.cc"
struct Rec { int *a; const char *b; };
std::vector<Rec> gv;
std::basic_string<char> gs;
Rec gr;
void push() { int x; char c; gv.push_back(Rec{&x, &c}); }
void assign() { int x; char c; gr = Rec{&x, &c}; }
void append() { char buf[4] = {}; gs.append(buf); }
)cpp");
  // Storing a struct holding two pointers is one escape, into a container
  // of the library or not; a container holding no pointers (a string) keeps
  // none of what it is given.
  EXPECT_THAT(obligationsOf("push"), ElementsAre("escape@12:43"));
  EXPECT_THAT(obligationsOf("assign"), ElementsAre("escape@13:35"));
  EXPECT_THAT(obligationsOf("append"), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, StoredTemporariesOfUserConstructors) {
  extract(R"cpp(
# 1 "system.h" 3
namespace std {
template <class T> struct vector { void push_back(T &&); };
} // namespace std
# 6 "input.cc"
struct Holder { Holder(int *p) : p(p) {} int *p; };
Holder G(nullptr);
std::vector<Holder> gv;
void global() { int x; G = Holder(&x); }
void out(Holder *o) { int x; *o = Holder(&x); }
void pushed() { int x; gv.push_back(Holder(&x)); }
void local() { int x; Holder h(&x); Holder k = Holder(&x); }
struct Value { Value(int *p) : v(*p) {} int v; };
Value GV(nullptr);
std::vector<Value> vv;
void value() { int x; GV = Value(&x); vv.push_back(Value(&x)); }
)cpp");
  // A temporary a user-provided constructor constructs is the caller's own
  // (its Into exports are decided), and what stores it stores what it was
  // given: one escape per store, as for a braced list.
  EXPECT_EQ(countOf(obligationsOf("global"), "escape"), 1u);
  EXPECT_EQ(countOf(obligationsOf("out"), "escape"), 1u);
  EXPECT_EQ(countOf(obligationsOf("pushed"), "escape"), 1u);
  EXPECT_EQ(countOf(obligationsOf("local"), "escape"), 0u);
  // A class holding no pointers keeps none of what it is given.
  EXPECT_EQ(countOf(obligationsOf("value"), "escape"), 0u);
}

TEST_F(UnsafetyScoreExtractorTest, IntegerLocalsPassPointersToUnknownCallees) {
  extract(R"cpp(
void ext(long);
int *gp;
void viaLocal() { long v = (long)gp; ext(v); }
void plain() { long n = 3; ext(n); }
)cpp");
  // The integer a pointer is converted to where a local is initialized
  // passes the pointer, as `ext((long)gp)` would.
  EXPECT_THAT(unresolvedOf("viaLocal"), ElementsAre("ext:0=pointer"));
  EXPECT_THAT(unresolvedOf("plain"), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, ForwardedStoresInSystemContainers) {
  extract(R"cpp(
# 1 "system.h" 3
namespace std {
template <class T> struct function {
  template <class F> function(F);
  void operator()() const;
};
template <class T> struct reference_wrapper {
  reference_wrapper(T &);
  T *p;
};
template <class T> struct vector {
  template <class... A> void emplace_back(A &&...);
  template <class It> void assign(It b, It e);
};
} // namespace std
# 18 "input.cc"
struct Base { virtual ~Base(); };
struct Der : Base {};
struct P { int *a; int *b; };
std::vector<Base *> gvb;
std::vector<std::function<void()>> gvf;
std::vector<std::reference_wrapper<int>> gvr;
std::vector<P> gvp;
std::vector<int *> gv;
void derived() { Der d; gvb.emplace_back(&d); }
void lambda() { int x; gvf.emplace_back([&x] {}); }
void ref() { int x; gvr.emplace_back(x); }
void aggregate() { int x; gvp.emplace_back(&x, &x); }
void range() { int x; int *a[1] = {&x}; gv.assign(a, a + 1); }
)cpp");
  // What a container that may hold pointers is given escapes, one per call
  // whatever it is given: a derived pointer, a closure, the members of an
  // aggregate, a range, or an lvalue it may keep by reference.
  EXPECT_THAT(ofCategory(obligationsOf("derived"), "escape"),
              ElementsAre("escape@26:42"));
  EXPECT_THAT(ofCategory(obligationsOf("lambda"), "escape"),
              ElementsAre("escape@27:41"));
  EXPECT_THAT(ofCategory(obligationsOf("ref"), "escape"),
              ElementsAre("escape@28:38"));
  EXPECT_THAT(ofCategory(obligationsOf("aggregate"), "escape"),
              ElementsAre("escape@29:44"));
  EXPECT_THAT(ofCategory(obligationsOf("range"), "escape"),
              ElementsAre("escape@30:51"));
}

TEST_F(UnsafetyScoreExtractorTest, SmartPointersAdoptPointers) {
  extract(R"cpp(
# 1 "system.h" 3
namespace std {
template <class T> struct unique_ptr {
  unique_ptr();
  explicit unique_ptr(T *);
  unique_ptr &operator=(unique_ptr &&);
  void reset(T *);
  T *p;
};
template <class T> struct shared_ptr {
  shared_ptr();
  template <class Y> shared_ptr(const shared_ptr<Y> &, T *);
  template <class Y> void reset(Y *);
  T *p;
};
} // namespace std
# 18 "input.cc"
std::unique_ptr<int> gu;
std::shared_ptr<int> gs;
void resets() { int x; gu.reset(&x); gs.reset(&x); }
void adopt() { int x; gu = std::unique_ptr<int>(&x); }
void local() { int x; std::unique_ptr<int> l(&x); }
void alias() { int x; std::shared_ptr<int> l(gs, &x); }
)cpp");
  // A smart pointer holds the raw pointer it adopts; an aliasing one does
  // not keep what it points to alive, wherever it is.
  EXPECT_THAT(ofCategory(obligationsOf("resets"), "escape"),
              ElementsAre("escape@21:33", "escape@21:47"));
  EXPECT_THAT(ofCategory(obligationsOf("adopt"), "escape"),
              ElementsAre("escape@22:26"));
  EXPECT_THAT(ofCategory(obligationsOf("local"), "escape"), IsEmpty());
  EXPECT_THAT(ofCategory(obligationsOf("alias"), "escape"),
              ElementsAre("escape@24:50"));
}

TEST_F(UnsafetyScoreExtractorTest, LocalViewsAreNotOwnStorage) {
  extract(R"cpp(
# 1 "system.h" 3
namespace std {
template <class T> struct span {
  span(T *, unsigned long);
  T *begin() const;
  T *end() const;
  T *p;
  unsigned long n;
};
template <class _ForwardIterator, class _Tp>
void fill(_ForwardIterator, _ForwardIterator, const _Tp &);
template <class T> struct tuple {
  tuple(T);
  tuple &operator=(const tuple &);
  T v;
};
} // namespace std
# 18 "input.cc"
int *garr[4];
int *g1;
void viaSpan() { int x; std::span<int *> s(garr, 4); std::fill(s.begin(), s.end(), &x); }
void viaTuple() { int x; int *p = &x; std::tuple<int *&> t(g1); t = std::tuple<int *&>(p); }
void rebind() { int x; int *a[1] = {&x}; std::span<int *> s(garr, 4); s = std::span<int *>(a, 1); }
)cpp");
  // Storing in an object holding references stores through them; rebinding
  // a view stores nothing. (What the algorithms store, through a view or
  // not, is not looked for.)
  EXPECT_THAT(ofCategory(obligationsOf("viaSpan"), "escape"), IsEmpty());
  EXPECT_THAT(ofCategory(obligationsOf("viaTuple"), "escape"),
              testing::Not(IsEmpty()));
  EXPECT_THAT(ofCategory(obligationsOf("rebind"), "escape"), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, ClosuresFlowingIntoWhatIsReturned) {
  extract(R"cpp(
# 1 "system.h" 3
namespace std {
template <class T> struct function {
  function();
  template <class F> function(F);
  template <class F> function &operator=(F);
};
} // namespace std
# 10 "input.cc"
struct W { std::function<void()> f; };
auto local() { int x = 0; auto l = [&x] { ++x; }; return l; }
std::function<void()> wrapped() { int x = 0; std::function<void()> f = [&x] { ++x; }; return f; }
std::function<void()> assigned() { int x = 0; std::function<void()> f; f = [&x] { ++x; }; return f; }
W aggregate() { int x = 0; return W{[&x] { ++x; }}; }
auto initCapture() { int x = 0; return [&r = x] { ++r; }; }
int computed() { int x = 0; auto l = [&x](int) { return x; }; return l(0); }
)cpp");
  // A lambda returned, or the initializer of a local variable returned
  // (a lambda, or a wrapper constructed from one), is looked at: not what is
  // assigned to the variable, what an aggregate returned holds, nor what a
  // call of it computes.
  EXPECT_THAT(obligationsOf("local"), ElementsAre("escape@12:38"));
  EXPECT_THAT(obligationsOf("wrapped"), ElementsAre("escape@13:74"));
  for (const char *Fn : {"assigned", "aggregate"})
    EXPECT_THAT(ofCategory(obligationsOf(Fn), "escape"), IsEmpty()) << Fn;
  EXPECT_THAT(obligationsOf("initCapture"), ElementsAre("escape@16:42"));
  EXPECT_THAT(ofCategory(obligationsOf("computed"), "escape"), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, CFunctionsKeepingPointers) {
  extract(R"cpp(
# 1 "system.h" 3
extern "C" {
typedef struct FILE FILE;
extern FILE *stdout;
int setvbuf(FILE *, char *, int, unsigned long);
typedef unsigned long pthread_key_t;
int pthread_setspecific(pthread_key_t, const void *);
typedef struct opaque *pthread_t;
int pthread_create(pthread_t *, const void *, void *(*)(void *), void *);
typedef struct queue *dispatch_queue_t;
void dispatch_async_f(dispatch_queue_t, void *, void (*)(void *));
}
# 14 "input.cc"
void work(void *);
void *run(void *);
void async(dispatch_queue_t q) { int x; dispatch_async_f(q, &x, work); }
void buffer() { char buf[64]; setvbuf(stdout, buf, 0, sizeof buf); }
void specific(pthread_key_t k) { int x; pthread_setspecific(k, &x); }
void thread() { int x; pthread_t t; pthread_create(&t, nullptr, run, &x); }
)cpp");
  // Only what the function gives another thread escapes: not the thread
  // handle it writes, nor the function it runs. What other C functions keep
  // (a stream's buffer, a thread's value) is not looked for.
  EXPECT_THAT(ofCategory(obligationsOf("async"), "escape"),
              ElementsAre("escape@17:61"));
  EXPECT_THAT(ofCategory(obligationsOf("buffer"), "escape"), IsEmpty());
  EXPECT_THAT(ofCategory(obligationsOf("specific"), "escape"), IsEmpty());
  EXPECT_THAT(ofCategory(obligationsOf("thread"), "escape"),
              ElementsAre("escape@20:70"));
}

TEST_F(UnsafetyScoreExtractorTest, ObjectsOfUnresolvedConstructorsAndNew) {
  extract(R"cpp(
struct N { N(); };
struct H { int *p = nullptr; };
H *gp;
void construct() { N n; }
void allocate() { gp = new H; }
)cpp");
  // The object a constructor the translation unit does not define constructs
  // may escape, as the object of a member function. What a `new` allocates
  // escapes with its pointer only: what it holds escapes where it is
  // initialized (here, with nothing). The pointer is a fresh allocation,
  // storage of the function's own.
  EXPECT_THAT(unresolvedOf("construct"),
              ElementsAre("N::N:this=reference,own"));
  EXPECT_THAT(obligationsOf("allocate"),
              ElementsAre("escape@6:22=fresh-allocation"));
}

TEST_F(UnsafetyScoreExtractorTest, PlacementAndArenaNew) {
  extract(R"cpp(
typedef unsigned long size_t;
struct Arena {};
void *operator new(size_t, void *p) noexcept;
void *operator new(size_t, Arena &);
struct T { int x; };
T *g;
void placed(void *buf) { g = new (buf) T; }
void arena(Arena &a) { g = new (a) T; }
void fresh() { g = new (::operator new(sizeof(T))) T; }
void notFresh(void *buf) { g = new (static_cast<char *>(buf) + 0) T; }
struct V {
  T *m_buffer;
  alignas(T) char m_inline[8];
  void copy(const V &other) { m_buffer = other.m_buffer; }
  void inl(V &other) { m_buffer = reinterpret_cast<T *>(other.m_inline); }
};
)cpp");
  // Placement `new` constructs in what it is given; a `new` given an arena
  // by reference is taken to allocate (an approximation).
  EXPECT_THAT(ofCategory(obligationsOf("placed"), "escape"),
              ElementsAre(testing::HasSubstr("")));
  EXPECT_THAT(ofCategory(obligationsOf("arena"), "escape"),
              ElementsAre(testing::HasSubstr("=fresh-allocation")));
  // Constructing in a fresh allocation gives a fresh object; in what the
  // function is given, not.
  EXPECT_THAT(ofCategory(obligationsOf("fresh"), "escape"),
              ElementsAre(testing::HasSubstr("=fresh-allocation")));
  EXPECT_THAT(ofCategory(obligationsOf("notFresh"), "escape"),
              ElementsAre(testing::Not(testing::HasSubstr("fresh"))));
  // What another object of the class holds is not the object's own.
  for (const char *Name : {"V::copy", "V::inl"})
    EXPECT_THAT(ofCategory(obligationsOf(Name), "escape"),
                ElementsAre(testing::HasSubstr("=into:this")))
        << Name;
}

TEST_F(UnsafetyScoreExtractorTest, OwnStorageOfTheObject) {
  extract(R"cpp(
# 1 "system.h" 3
typedef unsigned long size_t;
extern "C" void *malloc(size_t);
void *sized(size_t) __attribute__((alloc_size(1)));
# 5 "input.cc" 2
void *plain(size_t);
void *fake(void *p) __attribute__((malloc, alloc_size(2)));
void *fake(void *p) { return p; }
struct B { int b; };
struct D : B {
  int *buf;
  B base;
  D *next;
  alignas(int) char inl[8];
  int *fromMalloc(size_t n) { return static_cast<int *>(malloc(n)); }
  int *fromSized(size_t n) { return static_cast<int *>(sized(n)); }
  int *fromNew(size_t n) { return static_cast<int *>(operator new(n)); }
  int *fromPlain(size_t n) { return static_cast<int *>(plain(n)); }
  void store(size_t n) { buf = static_cast<int *>(malloc(n)); }
  int *fromFake(void *p) { return static_cast<int *>(fake(p)); }
  void storeFake(void *p) { raw = fake(p); }
  void self() { next = this; buf = reinterpret_cast<int *>(inl); }
  void copy() { buf = next->buf; }
  void param(int *p) { buf = p; }
  D *ofPart() { return static_cast<D *>(&base); }
  D *ofWhole() { return static_cast<D *>(static_cast<B *>(this)); }
  void *raw;
  int *stored(void *p) { raw = p; return static_cast<int *>(raw); }
};
)cpp");
  // A fresh allocation is the function's own, whatever its size: a cast of
  // it is charged in the body, storing it lets nothing escape. A function
  // that is only declared is not taken to allocate.
  for (const char *Name : {"D::fromMalloc", "D::fromSized", "D::fromNew"})
    EXPECT_THAT(ofCategory(obligationsOf(Name), "cast"),
                ElementsAre(testing::Not(testing::HasSubstr("="))))
        << Name;
  // Nor is one of the project that its attributes say allocates: nothing
  // checks them (`fake` returns its parameter).
  for (const char *Name : {"D::fromPlain", "D::fromFake"})
    EXPECT_THAT(ofCategory(obligationsOf(Name), "cast"),
                ElementsAre(testing::HasSubstr("=opaque:0")))
        << Name;
  EXPECT_THAT(ofCategory(obligationsOf("D::store"), "escape"),
              ElementsAre(testing::HasSubstr("=fresh-allocation")));
  EXPECT_THAT(ofCategory(obligationsOf("D::storeFake"), "escape"),
              ElementsAre(testing::HasSubstr("=into:this")));
  // What is only reached through the object, stored in it, does not escape
  // it; a parameter does, up to where the callers have the object.
  EXPECT_THAT(ofCategory(obligationsOf("D::self"), "escape"),
              ElementsAre(testing::HasSubstr("=own-storage"),
                          testing::HasSubstr("=own-storage")));
  EXPECT_THAT(ofCategory(obligationsOf("D::copy"), "escape"),
              ElementsAre(testing::HasSubstr("=own-storage")));
  EXPECT_THAT(ofCategory(obligationsOf("D::param"), "escape"),
              ElementsAre(testing::HasSubstr("=into:this")));
  // A downcast of a part of the object is charged in the body; one of the
  // whole object is the callers'.
  EXPECT_THAT(ofCategory(obligationsOf("D::ofPart"), "cast"),
              ElementsAre(testing::Not(testing::HasSubstr("="))));
  EXPECT_THAT(ofCategory(obligationsOf("D::ofWhole"), "cast"),
              ElementsAre(testing::HasSubstr("=exported:this")));
  // A field the function gives a parameter has the parameter's value: its
  // cast stays the callers'. It may also have the value it had before, a
  // part of the object (the analysis is flow-insensitive): charged once in
  // the body too.
  EXPECT_THAT(ofCategory(obligationsOf("D::stored"), "cast"),
              ElementsAre(testing::Not(testing::HasSubstr("="))));
  EXPECT_THAT(exportedForOf("D::stored"), ElementsAre("0:cast"));
}

TEST_F(UnsafetyScoreExtractorTest, FieldsAssignedThroughThisOrInALambda) {
  extract(R"cpp(
struct S {
  void *raw;
  int *deref(void *p) {
    (*this).raw = p;
    return static_cast<int *>((*this).raw);
  }
  auto make() {
    return [this](void *p) {
      raw = p;
      return static_cast<int *>(raw);
    };
  }
};
)cpp");
  // A field given a parameter, through `*this` or in a lambda capturing
  // `this`, has the parameter's value: its cast stays the callers' (and its
  // value from before, a part of the object, is charged in the body).
  for (const char *Name : {"S::deref", "operator()"}) {
    EXPECT_THAT(ofCategory(obligationsOf(Name), "cast"),
                ElementsAre(testing::Not(testing::HasSubstr("="))))
        << Name;
    EXPECT_THAT(exportedForOf(Name), ElementsAre("0:cast")) << Name;
  }
}

TEST_F(UnsafetyScoreExtractorTest, InheritedSystemConstructors) {
  extract(R"cpp(
# 1 "system.h" 3
namespace std {
template <class F> struct holder {
  template <class G> holder(G g) { g(nullptr); }
};
} // namespace std
# 7 "input.cc"
struct Fn { void operator()(int *) const; };
struct Mine : std::holder<Fn> { using std::holder<Fn>::holder; };
void inherit() { Mine m(Fn{}); }
)cpp");
  EXPECT_THAT(addressTakenOf("inherit"), ElementsAre("Fn::operator()"));
}

TEST_F(UnsafetyScoreExtractorTest, LambdasInConstantInitializers) {
  extract(R"cpp(
constexpr auto fn = [](int *p) { return *p; };
int (*fp)(int *) = fn;
)cpp");
  EXPECT_THAT(addressTakenOf("fn"),
              ElementsAre(testing::HasSubstr("operator()")));
}

TEST_F(UnsafetyScoreExtractorTest, RuntimeEntryPoints) {
  extract(R"cpp(
__attribute__((constructor)) static void init(int *p) { *p = 1; }
__attribute__((destructor)) static void fini(int *p) { *p = 1; }
)cpp");
  EXPECT_THAT(addressTakenOf("init"), ElementsAre("init"));
  EXPECT_THAT(addressTakenOf("fini"), ElementsAre("fini"));
}

TEST_F(UnsafetyScoreExtractorTest, PastedNamesHaveDistinctKeys) {
  extract(R"cpp(
#define PAIR(x) int a_##x(int *p) { return *p; } int b_##x(int *p) { return *p; }
PAIR(1)
)cpp");
  const UnsafetyScoreEntitySummary *A = summaryOf(declNamed("a_1"));
  const UnsafetyScoreEntitySummary *B = summaryOf(declNamed("b_1"));
  ASSERT_TRUE(A && B && A->Definition && B->Definition);
  EXPECT_NE(A->Definition->Expansion, B->Definition->Expansion);
}

TEST_F(UnsafetyScoreExtractorTest, ReadableNamesOfLocalTypes) {
  extract(R"cpp(
namespace { struct Tag {}; }
namespace WTF {
void f(Tag, int *p) { *p = 1; }
template <class T> struct RefPtr {
  T *p;
  operator T *() { return &*p; }
};
} // namespace WTF
int *use(WTF::RefPtr<int> r) { return r; }
)cpp");
  std::map<std::string, std::string> Names;
  for (const auto &[Id, S] :
       getData(Summary)[UnsafetyScoreEntitySummary::summaryName()]) {
    const auto &U = static_cast<const UnsafetyScoreEntitySummary &>(*S);
    if (!U.TranslationUnit && !U.FilePath)
      Names[readableNameOf(Id)] = U.Internal ? "internal" : "external";
  }
  // A function of a type of the translation unit is local to it; the type
  // a conversion function converts to is not part of its name.
  EXPECT_EQ(Names, (std::map<std::string, std::string>{
                       {"WTF::f", "internal"},
                       {"WTF::RefPtr::operator (conversion)", "external"},
                       {"use", "external"}}));
}

TEST_F(UnsafetyScoreExtractorTest, TrapvOnlyWhereEmitted) {
  compiled();
  extract(R"cpp(
int h(int x = __INT_MAX__ + 0);
int defaults(int i) { return h(); }
int lambdas(int i) { return [i] { return i + 1; }(); }
)cpp",
          {"-std=c++20", "-ftrapv"});
  // A default argument is taken as checked where it is written; the numbered
  // name of a lambda does not matter.
  EXPECT_THAT(obligationsOf("h"), ElementsAre("overflow@2:27=trapv"));
  EXPECT_THAT(obligationsOf("operator()"), ElementsAre("overflow@4:44=trapv"));
}

TEST_F(UnsafetyScoreExtractorTest, ShiftsOnlyNeedTheExponentCheck) {
  compiled();
  extract(R"cpp(
int right(int a, int b) { return a >> b; }
unsigned left(unsigned a, int b) { return a << b; }
int signedLeft(int a, int b) { return a << b; }
)cpp",
          {"-std=c++17", "-fsanitize=shift-exponent"});
  EXPECT_THAT(obligationsOf("right"), ElementsAre("shift@2:36=sanitizer"));
  EXPECT_THAT(obligationsOf("left"), ElementsAre("shift@3:45=sanitizer"));
  // Before C++20, a signed left shift may overflow too.
  EXPECT_THAT(obligationsOf("signedLeft"), ElementsAre("shift@4:41"));
}

constexpr StringRef HardeningEdgeCasesHeader = R"cpp(
#pragma clang system_header
[[noreturn]] void __verbose_abort(const char *);
namespace std {
constexpr bool is_constant_evaluated() noexcept {
  return __builtin_is_constant_evaluated();
}
template <typename T> struct vector {
  T *data_;
  unsigned long size_;
  T &operator[](unsigned long n) {
    if constexpr (sizeof(T) == 0) {
      if (n >= size_)
        __verbose_abort("");
    }
    return data_[n];
  }
  T &front() {
    if (!std::is_constant_evaluated()) {
      if (size_ == 0)
        ((void)"", __builtin_trap());
    }
    return data_[0];
  }
};
template <typename T> struct unique_ptr;
template <typename T> struct unique_ptr<T[]> {
  T *p_;
  T &operator[](unsigned long i) const {
    if (i == ~0ul)
      __verbose_abort("");
    return p_[i];
  }
};
template <typename T> struct __wrap_iter {
  T *p;
  T &operator*() const { return *p; }
  __wrap_iter &operator++() { ++p; return *this; }
};
template <typename T> __wrap_iter<T> operator+(long n, __wrap_iter<T> it) {
  it.p += n;
  return it;
}
template <typename T> struct __bounded_iter {
  T *p, *e;
  T &operator*() const {
    if (p == e)
      __verbose_abort("");
    return *p;
  }
};
} // namespace std
)cpp";

TEST_F(UnsafetyScoreExtractorTest, HardeningEdgeCases) {
  AST = tooling::buildASTFromCodeWithArgs(
      R"cpp(
#include "edge.h"
int edges(std::vector<int> &v, std::unique_ptr<int[]> &u,
          std::__wrap_iter<int> it, std::__bounded_iter<int> b,
          unsigned long i) {
  return v[i] + v.front() + u[i] + *it + *(1 + it) + *++it + *b;
}
)cpp",
      {"-std=c++20", "-I/sys"}, "input.cc", "clang-tool",
      std::make_shared<PCHContainerOperations>(),
      tooling::getClangStripDependencyFileAdjuster(),
      {{"/sys/edge.h", HardeningEdgeCasesHeader.str()}});
  ASSERT_TRUE(AST);
  auto Extractor =
      makeTUSummaryExtractor(UnsafetyScoreEntitySummary::Name.str(), Builder);
  Extractor->HandleTranslationUnit(AST->getASTContext());
  // The check in a discarded `if constexpr` branch does not run; the one
  // under `!is_constant_evaluated()` does. Indexing a `unique_ptr<T[]>` is
  // not trusted to check its bounds, and dereferences it. Iterators are
  // charged when moved or dereferenced, and only a bounded one checks.
  EXPECT_THAT(obligationsOf("edges"),
              UnorderedElementsAre(
                  "bounds@6:13", "overflow@6:15", "bounds@6:19=hardening",
                  "overflow@6:27", "bounds@6:32", "null@6:32", "overflow@6:34",
                  "bounds@6:36", "overflow@6:40", "bounds@6:42", "bounds@6:46",
                  "overflow@6:52", "bounds@6:54", "bounds@6:55",
                  "overflow@6:60", "bounds@6:62=hardening"));
}

TEST_F(UnsafetyScoreExtractorTest, LibraryIterators) {
  constexpr const char *Header = R"cpp(
#pragma clang system_header
[[noreturn]] void __verbose_abort(const char *);
namespace std {
inline namespace __1 {
struct output_iterator_tag {};
struct random_access_iterator_tag {};
template <typename T> struct __wrap_iter {
  using iterator_category = random_access_iterator_tag;
  T *p;
  T &operator*() const { return *p; }
  __wrap_iter &operator++() { ++p; return *this; }
  __wrap_iter &operator--() { --p; return *this; }
  bool operator!=(const __wrap_iter &o) const { return p != o.p; }
};
template <typename T>
long operator-(__wrap_iter<T> a, __wrap_iter<T> b) { return a.p - b.p; }
template <typename T> __wrap_iter<T> operator-(__wrap_iter<T> a, long n) {
  a.p -= n;
  return a;
}
template <typename T> struct __bounded_iter {
  T *p, *b, *e;
  T &operator*() const {
    if (p == e)
      __verbose_abort("");
    return *p;
  }
  __bounded_iter &operator--() {
    if (p == b)
      __verbose_abort("");
    --p;
    return *this;
  }
};
template <typename It> struct reverse_iterator {
  It current;
  decltype(*current) operator*() const {
    It tmp = current;
    return *--tmp;
  }
};
template <typename T> struct vector {
  using value_type = T;
  T *b, *e;
  __wrap_iter<T> begin() { return {b}; }
  __wrap_iter<T> end() { return {e}; }
  void push_back(const T &);
};
template <typename C> struct back_insert_iterator {
  using iterator_category = output_iterator_tag;
  C *c;
  back_insert_iterator &operator=(const typename C::value_type &);
  back_insert_iterator &operator*() { return *this; }
  back_insert_iterator &operator++() { return *this; }
};
namespace ranges {
template <typename V> struct transform_view {
  struct __iterator {
    int &operator*() const;
    __iterator &operator++();
  };
};
} // namespace ranges
} // namespace __1
} // namespace std
)cpp";
  AST = tooling::buildASTFromCodeWithArgs(
      R"cpp(
#include "iter.h"
int loop(std::vector<int> &v) {
  int s = 0;
  for (int x : v) s ^= x;
  for (auto it = v.begin(); it != v.end(); ++it) s ^= 1;
  return s;
}
long diff(std::__wrap_iter<int> a, std::__wrap_iter<int> b) { return a - b; }
int back(std::__wrap_iter<int> a) { return *(a - 1L); }
void insert(std::back_insert_iterator<std::vector<int>> o) { *o; ++o; }
int view(std::ranges::transform_view<int>::__iterator it) { return *it; }
int rev(std::reverse_iterator<std::__bounded_iter<int>> r,
        std::reverse_iterator<std::__wrap_iter<int>> w) { return *r + *w; }
)cpp",
      {"-std=c++20", "-I/sys"}, "input.cc", "clang-tool",
      std::make_shared<PCHContainerOperations>(),
      tooling::getClangStripDependencyFileAdjuster(),
      {{"/sys/iter.h", Header}});
  ASSERT_TRUE(AST);
  auto Extractor =
      makeTUSummaryExtractor(UnsafetyScoreEntitySummary::Name.str(), Builder);
  Extractor->HandleTranslationUnit(AST->getASTContext());
  auto Bounds = [&](StringRef Name) {
    std::vector<std::string> Out;
    for (const std::string &O : obligationsOf(Name))
      if (StringRef(O).starts_with("bounds@"))
        Out.push_back(O);
    return Out;
  };
  // Iterating a whole vector stays in its range; comparing iterators is not
  // charged, moving one is.
  EXPECT_THAT(Bounds("loop"), ElementsAre("bounds@6:44"));
  // The difference of two iterators moves neither; `a - 1` moves one.
  EXPECT_THAT(Bounds("diff"), testing::IsEmpty());
  EXPECT_THAT(Bounds("back"),
              UnorderedElementsAre("bounds@10:44", "bounds@10:48"));
  // An inserter has no range.
  EXPECT_THAT(Bounds("insert"), testing::IsEmpty());
  // The iterators of views are in namespaces nested in std.
  EXPECT_THAT(Bounds("view"), UnorderedElementsAre("bounds@12:68"));
  // An adaptor checks what the iterator it adapts checks.
  EXPECT_THAT(Bounds("rev"),
              UnorderedElementsAre("bounds@14:66=hardening", "bounds@14:71"));
}

TEST_F(UnsafetyScoreExtractorTest, WebKitIndirectCallsTheCheckerSkips) {
  extract(std::string(WebKitMocks) + R"cpp(
using Fn = void (*)(Node *);
Fn getFn();
extern Fn table[2];
void viaVariable(Fn fp) { fp(getNode()); }
void viaCall() { getFn()(getNode()); }
void viaElement() { table[0](getNode()); }
void viaConditional(Fn a, Fn b, bool c) { (c ? a : b)(getNode()); }
)cpp");
  // The checker reports the argument of a call through a variable, but
  // does not look at the others. What it would decide is about the Lifetime
  // obligation of what any callee may do with the argument.
  EXPECT_THAT(unresolvedOf("viaVariable"),
              ElementsAre(testing::HasSubstr("if:webkit-ref-counted")));
  for (const char *Name : {"viaCall", "viaElement", "viaConditional"})
    for (const std::string &O : unresolvedOf(Name))
      EXPECT_THAT(O, testing::Not(testing::HasSubstr("webkit"))) << Name;
}

TEST_F(UnsafetyScoreExtractorTest, OwnerInvariantOfOwnPointerFields) {
  extract(R"cpp(
struct Node { int v; void f(); };
struct [[gsl::Owner]] Box {
  int *p;
  Node *n;
  Box *other;
  int get() const { return *p; }
  int viaThis() { return *this->p; }
  int member() { return n->v; }
  void call() { n->f(); }
  int paren() { return (*n).v; }
  int index(int i) { return p[i]; }
  int offset() { return *(p + 1); }
  int ofOther(const Box &b) { return *b.p; }
  int ofOtherField() { return *other->p; }
  static int ofStatic(Box *b) { return *b->p; }
  int local() { int *q = p; return *q; }
  int lambda() { return [this] { return *p; }(); }
  Box(int *q) : p(q) { *p = 0; }
  ~Box() { *p = 0; }
};
int outside(Box &b) { return *b.p; }
)cpp");
  EXPECT_THAT(ownerInvariantObligations(),
              UnorderedElementsAre(
                  // get, viaThis, member, call, paren.
                  "null@7:28 Box", "lifetime@7:28 Box", "null@8:26 Box",
                  "lifetime@8:26 Box", "null@9:26 Box", "lifetime@9:26 Box",
                  "null@10:18 Box", "lifetime@10:18 Box", "null@11:25 Box",
                  "lifetime@11:25 Box",
                  // `other->`; of what the other object points to, only
                  // the Lifetime obligation (ofOther, ofOtherField,
                  // ofStatic, outside).
                  "null@15:37 Box", "lifetime@15:37 Box", "lifetime@14:38 Box",
                  "lifetime@15:31 Box", "lifetime@16:40 Box",
                  "lifetime@22:30 Box"));
  // Indexing and arithmetic compute what may leave what the class owns.
  EXPECT_THAT(
      obligationsOf("Box::index"),
      UnorderedElementsAre("bounds@12:32", "null@12:32", "lifetime@12:32"));
  EXPECT_THAT(
      obligationsOf("Box::offset"),
      UnorderedElementsAre("bounds@13:29", "null@13:25", "lifetime@13:25"));
  // The class keeps what the pointer fields of another object point to
  // alive as long as that object (a parameter, what a pointer points to),
  // but whether they are null is up to that object. It says nothing about
  // locals, lambdas, constructors and destructors.
  EXPECT_THAT(
      obligationsOf("Box::ofOther"),
      UnorderedElementsAre("null@14:38", "lifetime@14:38=owner-invariant"));
  EXPECT_THAT(obligationsOf("Box::ofOtherField"),
              UnorderedElementsAre("null@15:31",
                                   "lifetime@15:31=owner-invariant",
                                   "null@15:37=owner-invariant",
                                   "lifetime@15:37=owner-invariant"));
  EXPECT_THAT(withoutLocations(obligationsOf("Box::local")),
              UnorderedElementsAre("null", "lifetime"));
  // (The constructor also stores `q` in the object, an escape; and `*p` is
  // `*q`, as it initializes `p` with it.)
  EXPECT_THAT(
      withoutLocations(obligationsOf("Box::Box")),
      UnorderedElementsAre("null", "lifetime=opaque:0", "escape=into:this"));
  EXPECT_THAT(withoutLocations(obligationsOf("Box::~Box")),
              UnorderedElementsAre("null", "lifetime"));
  // The class is located for reports.
  const UnsafetyScoreEntitySummary *Class = summaryOf(declNamed("Box"));
  ASSERT_TRUE(Class && Class->OwnerInvariant);
  EXPECT_EQ(Class->OwnerInvariant->Line, 3u);
  EXPECT_EQ(Class->OwnerInvariant->Column, 23u);
  EXPECT_FALSE(summaryOf(declNamed("Node")) &&
               summaryOf(declNamed("Node"))->OwnerInvariant);
}

TEST_F(UnsafetyScoreExtractorTest, OwnerInvariantOfOtherObjects) {
  extract(R"cpp(
#define OWNED __attribute__((swift_attr("import_owned")))
struct Impl { int x; void ref(); };
inline void refIfNotNull(Impl *p) { if (p) p->ref(); }
struct Traits { static Impl *unwrap(Impl *const &p) { return p; } };
struct OWNED Ptr {
  Ptr(const Ptr &o) : m_ptr(o.m_ptr) { refIfNotNull(Traits::unwrap(o.m_ptr)); }
  Impl *get() const [[clang::lifetimebound]] { return m_ptr; }
  Impl &operator*() const [[clang::lifetimebound]] { return *m_ptr; }
  Impl *m_ptr;
};
struct Holder { Ptr p; };
void use(Impl *p);
void useRef(Impl &r);
Ptr make();
int field(const Ptr &o) { return o.m_ptr->x; }
int accessor(Ptr o) { return o.get()->x; }
int local() { Ptr p = make(); return p.get()->x; }
int temporary() { return make().get()->x; }
int member(const Holder &h) { return h.p.get()->x; }
void pass(const Ptr &o) { use(o.get()); useRef(*o); }
)cpp");
  EXPECT_THAT(ownerInvariantObligations(),
              UnorderedElementsAre(
                  // The copy constructor reads what the other object holds
                  // (seen through `unwrap`), alive as long as it is.
                  "argument@7:40 Ptr",
                  // A parameter, by reference or by value, a local, a
                  // temporary, a field of a parameter.
                  "lifetime@16:41 Ptr", "lifetime@17:37 Ptr",
                  "lifetime@18:45 Ptr", "lifetime@19:38 Ptr",
                  "lifetime@20:47 Ptr",
                  // (`*m_ptr` of `this`, as before.)
                  "null@9:61 Ptr", "lifetime@9:61 Ptr",
                  // Passing a pointer, and an object a reference designates.
                  "argument@21:27 Ptr", "argument@21:41 Ptr"));
  // Nothing is left for the callers of the copy constructor to decide about
  // what the other object points to; whether it is null is the callee's.
  EXPECT_THAT(callsOf("Ptr::Ptr"),
              testing::Contains(testing::StartsWith(
                  "direct:refIfNotNull@7:40 0:live:owner")));
  EXPECT_THAT(withoutLocations(obligationsOf("field")),
              UnorderedElementsAre("null", "lifetime=owner-invariant"));
}

TEST_F(UnsafetyScoreExtractorTest, OwnerInvariantNotOfWhatMayBeGone) {
  extract(R"cpp(
#define OWNED __attribute__((swift_attr("import_owned")))
struct Impl { int x; };
struct OWNED Ptr {
  Impl *get() const [[clang::lifetimebound]] { return m_ptr; }
  Impl *m_ptr;
};
struct Plain {
  Impl *get() const [[clang::lifetimebound]] { return m_ptr; }
  Impl *m_ptr;
};
const Ptr &global();
Ptr gPtr;
int plain(const Plain &o) { return o.get()->x; }
int fromCall() { return global().get()->x; }
int localRef() { const Ptr &r = global(); return r.get()->x; }
int ofGlobal() { return gPtr.get()->x; }
int kept(const Ptr &o) { Impl *p = o.get(); return p->x; }
int captured(const Ptr &o) { return [&o] { return o.get()->x; }(); }
int throughPointer(const Ptr *o) { return o->m_ptr->x; }
)cpp");
  // Only what a pointer to an owner points to is kept alive by it; the
  // pointer is charged where it is dereferenced (`o->`), once.
  EXPECT_THAT(ownerInvariantObligations(),
              UnorderedElementsAre("lifetime@20:51 Ptr"));
  EXPECT_THAT(obligationsOf("throughPointer"),
              UnorderedElementsAre("null@20:44", "lifetime@20:44=exported:0",
                                   "null@20:51",
                                   "lifetime@20:51=owner-invariant"));
}

TEST_F(UnsafetyScoreExtractorTest, OwnerInvariantNotOfInvalidatedUses) {
  extract(R"cpp(
struct Impl { int x; };
struct [[gsl::Owner]] Box {
  Box();
  ~Box();
  Impl *get() const [[clang::lifetimebound]] { return m_ptr; }
  Impl *m_ptr;
};
int invalidated() {
  Box b;
  Impl *p = b.get();
  b.~Box();
  return p->x;
}
int freedBehindItsBack() {
  Box b;
  delete b.get();
  return b.get()->x;
}
)cpp");
  // What the owner held may be gone once it is destroyed: the use the
  // lifetime safety analysis reports is charged, and the owner does not
  // decide the dereference of what a variable keeps.
  EXPECT_THAT(reportedOf("invalidated"), ElementsAre("invalidated@13:13"));
  EXPECT_THAT(lifetimes(obligationsOf("invalidated")),
              testing::Not(Contains(testing::EndsWith("=owner-invariant"))));
  // Freeing what the owner owns behind its back breaks the invariant the
  // class is trusted for, which is not looked for (as for `this`).
  EXPECT_THAT(ownerInvariantObligations(),
              UnorderedElementsAre("lifetime@18:17 Box"));
}

TEST_F(UnsafetyScoreExtractorTest, OwnerInvariantOfFieldsOfThis) {
  extract(R"cpp(
#define OWNED __attribute__((swift_attr("import_owned")))
struct Impl { int x; };
struct OWNED Ptr {
  Impl *get() const [[clang::lifetimebound]] { return m_ptr; }
  Impl *m_ptr;
};
struct W {
  Ptr p;
  W() { (void)p.get()->x; }
  ~W() { (void)p.get()->x; }
  int f() const { return p.get()->x; }
  auto later() { return [this] { return p.get()->x; }; }
};
int viaParam(const W &w) { return w.p.get()->x; }
)cpp");
  // The object `this` points to is alive during a member function of any
  // class, as one a reference parameter designates is: the caller pays for
  // it. Not in a constructor or destructor, whose fields may not be
  // constructed or be destroyed, nor in a lambda capturing `this`, which may
  // be called once the object is gone.
  EXPECT_THAT(ownerInvariantObligations(),
              UnorderedElementsAre("lifetime@12:33 Ptr", "lifetime@15:44 Ptr"));
  EXPECT_THAT(withoutLocations(obligationsOf("W::f")),
              UnorderedElementsAre("null", "lifetime=owner-invariant"));
}

TEST_F(UnsafetyScoreExtractorTest, OwnerInvariantOfWhichClasses) {
  extract(R"cpp(
struct [[gsl::Owner]] Base { int *p; };
struct [[gsl::Owner]] Derived : Base {
  int get() { return *p; }
};
struct Plain {
  int *p;
  int get() { return *p; }
};
struct __attribute__((swift_attr("import_owned"))) SelfContained {
  int *p;
  int get() { return *p; }
};
struct __attribute__((swift_attr("import_reference"))) Shared {
  int *p;
  int get() { return *p; }
};
template <typename T> struct [[gsl::Owner]] Holder {
  T *p;
  T get() { return *p; }
};
template <typename T>
struct __attribute__((swift_attr("import_owned"))) SwiftHolder {
  T *p;
  T get() { return *p; }
};
int use(Holder<int> &a, Holder<long> &b, SwiftHolder<int> &c) {
  return a.get() + b.get() + c.get();
}
)cpp");
  // Not the fields of a base, nor classes that do not say they own them;
  // the base keeps what its fields point to alive as long as `*this` is.
  EXPECT_THAT(ownerInvariantObligations(),
              UnorderedElementsAre(
                  "lifetime@4:22 Base", "null@12:22 SelfContained",
                  "lifetime@12:22 SelfContained", "null@20:20 Holder<int>",
                  "lifetime@20:20 Holder<int>", "null@20:20 Holder<long>",
                  "lifetime@20:20 Holder<long>", "null@25:20 SwiftHolder<int>",
                  "lifetime@25:20 SwiftHolder<int>"));
}

TEST_F(UnsafetyScoreExtractorTest, OwnerInvariantOnlyWhereNothingElseDecides) {
  compiled();
  extract(R"cpp(
struct [[gsl::Owner]] Box {
  int *p;
  int get() { return *p; }
  int byBlock() { return ^{ return *p; }(); }
};
)cpp",
          {"-std=c++20", "-fsanitize=null", "-fblocks"});
  // The sanitizer checks for null; a block may run once the object is gone.
  EXPECT_THAT(obligationsOf("Box::get"),
              UnorderedElementsAre("null@4:22=sanitizer",
                                   "lifetime@4:22=owner-invariant"));
  EXPECT_THAT(obligationsOf("Box::byBlock"),
              UnorderedElementsAre("null@5:36=sanitizer", "lifetime@5:36"));
}

TEST_F(UnsafetyScoreExtractorTest, OwnerInvariantOfSpecializationsSayingIt) {
  extract(R"cpp(
template <typename T> struct [[gsl::Owner]] Holder {
  T *p;
  T get() { return *p; }
};
template <> struct Holder<char> {
  char *p;
  char get() { return *p; }
};
template <typename T> struct Holder<T *> {
  T **p;
  T *get() { return *p; }
};
template <> struct [[gsl::Owner]] Holder<short> {
  short *p;
  short get() { return *p; }
};
template <typename T>
struct __attribute__((swift_attr("import_owned"))) SwiftHolder {
  T *p;
  T get() { return *p; }
};
template <> struct SwiftHolder<char> { char *p; char get() { return *p; } };
int use(Holder<int> &a, Holder<char> &b, Holder<int *> &c, Holder<short> &d,
        SwiftHolder<char> &e) {
  return a.get() + b.get() + *c.get() + d.get() + e.get();
}
)cpp");
  // An instantiation of an annotated template is annotated; an explicit or
  // partial specialization is a class of its own, which says nothing unless
  // annotated itself.
  EXPECT_THAT(ownerInvariantObligations(),
              UnorderedElementsAre(
                  "null@4:20 Holder<int>", "lifetime@4:20 Holder<int>",
                  "null@16:24 Holder<short>", "lifetime@16:24 Holder<short>"));
}

TEST_F(UnsafetyScoreExtractorTest, OwnerInvariantNotInCoroutines) {
  extract(R"cpp(
namespace std {
template <typename R, typename...> struct coroutine_traits {
  using promise_type = typename R::promise_type;
};
template <typename P = void> struct coroutine_handle {
  static coroutine_handle from_address(void *) noexcept;
};
template <> struct coroutine_handle<void> {
  template <typename P> coroutine_handle(coroutine_handle<P>) noexcept;
  static coroutine_handle from_address(void *) noexcept;
};
} // namespace std
struct Awaiter {
  bool await_ready() noexcept;
  void await_suspend(std::coroutine_handle<>) noexcept;
  void await_resume() noexcept;
};
struct Task {
  struct promise_type {
    Task get_return_object();
    Awaiter initial_suspend() noexcept;
    Awaiter final_suspend() noexcept;
    void return_value(int);
    void unhandled_exception();
  };
};
struct [[gsl::Owner]] Box {
  int *p;
  Task co() { co_await Awaiter(); co_return *p; }
  int deref() { return *(*this).p; }
};
)cpp");
  // A coroutine may resume once the object is gone; `(*this).p` is
  // `this->p`.
  EXPECT_THAT(ownerInvariantObligations(),
              UnorderedElementsAre("null@31:24 Box", "lifetime@31:24 Box"));
  EXPECT_THAT(obligationsOf("Box::co"),
              testing::Contains(testing::StartsWith("null@30:")));
}

TEST_F(UnsafetyScoreExtractorTest, OwnerInvariantNotOfSystemClasses) {
  // A class of a system header is not trusted for the member functions the
  // scored code defines for it: no summary would locate it for reports.
  AST = tooling::buildASTFromCodeWithArgs(
      R"cpp(
#include <own.h>
int Sys::get() { return *p; }
)cpp",
      {"-std=c++20", "-isystem/sys"}, "input.cc", "clang-tool",
      std::make_shared<PCHContainerOperations>(),
      tooling::getClangStripDependencyFileAdjuster(),
      {{"/sys/own.h", "struct [[gsl::Owner]] Sys { int *p; int get(); };"}});
  ASSERT_TRUE(AST);
  auto Extractor =
      makeTUSummaryExtractor(UnsafetyScoreEntitySummary::Name.str(), Builder);
  Extractor->HandleTranslationUnit(AST->getASTContext());
  EXPECT_THAT(ownerInvariantObligations(), testing::IsEmpty());
  EXPECT_THAT(withoutLocations(obligationsOf("Sys::get")),
              UnorderedElementsAre("null", "lifetime"));
}

TEST_F(UnsafetyScoreExtractorTest, OwnerInvariantOfOwnSmartPointerFields) {
  extract((SmartPointers + R"cpp(
namespace std {
template <class T> struct unique_ptr<T[]> {
  T *p;
  T &operator[](decltype(sizeof 0) i) const;
  explicit operator bool() const;
};
} // namespace std
struct S { int v; void f(); };
struct [[gsl::Owner]] Box {
  std::unique_ptr<S> u;
  std::shared_ptr<S> s;
  std::unique_ptr<int[]> a;
  std::unique_ptr<S> &r;
  Box *other;
  int deref() const { return (*u).v; }
  void call() { u->f(); s->f(); }
  int index(int i) { return a[i]; }
  int viaThis() { return (*this).u->v + this->s->v; }
  int checked() { return u ? u->v : 0; }
  int ofOther(const Box &b) { return b.u->v; }
  int ofOtherField() { return other->u->v; }
  int ofReference() { return r->v; }
  static int ofStatic(Box &b) { return b.u->v; }
  int lambda() { return [this] { return u->v; }(); }
  Box(std::unique_ptr<S> &q) : r(q) { u->f(); }
  ~Box() { u->f(); }
};
struct [[gsl::Owner]] Derived : Box {
  int get() { return u->v; }
};
struct Plain {
  std::unique_ptr<S> u;
  int get() { return u->v; }
};
)cpp")
              .str());
  // Only Null obligations: a smart pointer's dereference has no Lifetime
  // obligation of its own.
  EXPECT_THAT(ownerInvariantObligations(),
              UnorderedElementsAre(
                  // deref, call, index, viaThis; not lambda.
                  "null@36:31 Box", "null@37:18 Box", "null@37:26 Box",
                  "null@38:32 Box", "null@39:35 Box", "null@39:48 Box",
                  // `other->`, not what `other->u` points to.
                  "null@42:36 Box", "lifetime@42:36 Box"));
  // Indexing keeps its Bounds obligation.
  EXPECT_THAT(
      obligationsOf("Box::index"),
      UnorderedElementsAre("bounds@38:32", "null@38:32=owner-invariant"));
  // A check wins over the owner invariant, and trusts nothing.
  EXPECT_THAT(obligationsOf("Box::checked"),
              UnorderedElementsAre("null@40:31=known-non-null"));
  const UnsafetyScoreEntitySummary *Checked =
      summaryOf(declNamed("Box::checked"));
  ASSERT_TRUE(Checked);
  for (const Obligation &O : Checked->Obligations)
    EXPECT_FALSE(O.Trusts);
  // Not other objects, smart pointers a reference field designates, static
  // member functions, constructors, destructors, the fields of a base, or
  // classes that do not say they own them.
  for (StringRef F : {"Box::ofOther", "Box::ofReference", "Box::ofStatic",
                      "Box::Box", "Box::~Box", "Derived::get", "Plain::get"})
    EXPECT_THAT(nullObligations(obligationsOf(F)),
                ElementsAre(testing::Not(testing::HasSubstr("="))))
        << F;
}

// A smart pointer with what makes it null, and what makes one non-null.
constexpr StringRef NullingSmartPointers = R"cpp(
namespace std {
struct nothrow_t {};
extern const nothrow_t nothrow;
template <class T> struct unique_ptr {
  T *p;
  unique_ptr();
  unique_ptr(decltype(nullptr));
  explicit unique_ptr(T *);
  unique_ptr(unique_ptr &&);
  ~unique_ptr();
  unique_ptr &operator=(unique_ptr &&);
  unique_ptr &operator=(decltype(nullptr));
  T &operator*() const;
  T *operator->() const;
  T *get() const;
  T *release();
  void reset(T *q = nullptr);
  void swap(unique_ptr &);
  explicit operator bool() const;
};
template <class T> unique_ptr<T> make_unique();
template <class T> T &&move(T &t) { return static_cast<T &&>(t); }
template <class T, class U> T exchange(T &, U &&);
} // namespace std
void *operator new(decltype(sizeof 0), const std::nothrow_t &) noexcept;
void free(void *);
void touch();
struct S { int v; };
)cpp";

TEST_F(UnsafetyScoreExtractorTest, OwnerInvariantForFieldsMadeNull) {
  extract((NullingSmartPointers + R"cpp(
struct [[gsl::Owner]] Box {
  std::unique_ptr<S> u;
  S *p;
  int reset() { u.reset(); return u->v; }
  int resetNull() { u.reset(nullptr); return u->v; }
  int release() { delete u.release(); return u->v; }
  int assignNull() { u = nullptr; return u->v; }
  int assignEmpty() { u = {}; return u->v; }
  int moved() { std::unique_ptr<S> t = std::move(u); return u->v; }
  int exchanged() { std::exchange(u, nullptr); return u->v; }
  int swapped(std::unique_ptr<S> &o) { u.swap(o); return u->v; }
  int swappedInto(std::unique_ptr<S> &o) { o.swap(u); return u->v; }
  int before() { int v = u->v; u.reset(); return v; }
  int inLambda() { [this] { u.reset(); }(); return u->v; }
  int deleted() { delete p; return p->v; }
  int deletedGet() { delete u.get(); return u->v; }
  int assignedNull() { p = nullptr; return p->v; }
  int assignedZero() { p = 0; return p->v; }
  int freed() { free(p); return p->v; }
  int destroyed() { p->~S(); return p->v; }
  int other() { u.reset(); return p->v; }
};
)cpp")
              .str());
  // What a member function does to a field is part of what the class is
  // trusted for: the dereference after it is still discharged, whether the
  // field is a raw pointer or a smart pointer.
  for (StringRef F :
       {"Box::reset", "Box::resetNull", "Box::release", "Box::assignNull",
        "Box::assignEmpty", "Box::moved", "Box::exchanged", "Box::swapped",
        "Box::swappedInto", "Box::before", "Box::inLambda", "Box::deleted",
        "Box::deletedGet", "Box::assignedNull", "Box::assignedZero",
        "Box::freed", "Box::destroyed", "Box::other"})
    EXPECT_THAT(obligationsOf(F),
                testing::Contains(testing::EndsWith("=owner-invariant")))
        << F;
}

TEST_F(UnsafetyScoreExtractorTest, NullChecksFollowNonNullAssignments) {
  extract((NullingSmartPointers + R"cpp(
struct H {
  std::unique_ptr<S> u;
  S *p;
  int made() { u = std::make_unique<S>(); return u->v; }
  int resetNew() { u.reset(new S); return u->v; }
  int adopted() { u = std::unique_ptr<S>(new S); return u->v; }
  int rawNew() { p = new S; return p->v; }
  int nothrow() { p = new (std::nothrow) S; return p->v; }
  int resetMaybe(S *q) { u.reset(q); return u->v; }
  int madeThenCall() { u = std::make_unique<S>(); touch(); return u->v; }
};
int locals() {
  auto t = std::make_unique<S>();
  std::unique_ptr<S> w;
  w = std::make_unique<S>();
  return t->v + w->v;
}
)cpp")
              .str());
  // `new` throws rather than return null, unless it is `std::nothrow`;
  // `std::make_unique` never returns null; a call may change a field.
  for (StringRef F : {"H::made", "H::resetNew", "H::adopted", "H::rawNew"})
    EXPECT_THAT(nullObligations(obligationsOf(F)),
                ElementsAre(testing::EndsWith("=known-non-null")))
        << F;
  for (StringRef F : {"H::nothrow", "H::resetMaybe", "H::madeThenCall"})
    EXPECT_THAT(nullObligations(obligationsOf(F)),
                ElementsAre(testing::Not(testing::HasSubstr("="))))
        << F;
  EXPECT_THAT(nullObligations(obligationsOf("locals")),
              ElementsAre(testing::EndsWith("=known-non-null"),
                          testing::EndsWith("=known-non-null")));
}

TEST_F(UnsafetyScoreExtractorTest,
       OwnerInvariantOfSmartPointerFieldsOtherwise) {
  extract((SmartPointers + R"cpp(
struct S { int v; };
struct [[gsl::Owner]] Box {
  std::unique_ptr<S> u;
  int get() { return u.get()->v; }
  int star() { return u.operator*().v; }
  int arrow() { return u.operator->()->v; }
  int checked() { return u ? u.operator*().v : 0; }
};
)cpp")
              .str());
  // `u.get()->` dereferences the pointer the field holds; an explicit call
  // of the operator dereferences the smart pointer (and `u.operator->()->`
  // both).
  EXPECT_THAT(obligationsOf("Box::get"),
              UnorderedElementsAre("null@25:29=owner-invariant",
                                   "lifetime@25:29=owner-invariant"));
  EXPECT_THAT(obligationsOf("Box::star"),
              UnorderedElementsAre("null@26:25=owner-invariant"));
  EXPECT_THAT(obligationsOf("Box::arrow"),
              UnorderedElementsAre("null@27:26=owner-invariant",
                                   "null@27:38=owner-invariant",
                                   "lifetime@27:38=owner-invariant"));
  // A check discharges an explicit call too.
  EXPECT_THAT(obligationsOf("Box::checked"),
              UnorderedElementsAre("null@28:32=known-non-null"));
}

TEST_F(UnsafetyScoreExtractorTest, FilesAreEntities) {
  // Each file is an entity named by the hash of its path, with external
  // linkage, whose summary has nothing but the path.
  extract(R"cpp(
void f(int *p) { *p = 1; }
void g(int *p) { *p = 2; }
)cpp");
  const UnsafetyScoreEntitySummary *F = summaryOf(declNamed("f"));
  const UnsafetyScoreEntitySummary *G = summaryOf(declNamed("g"));
  ASSERT_TRUE(F && G);
  ASSERT_EQ(F->Files.size(), 1u);
  EXPECT_EQ(F->Files, G->Files);
  auto &Data = getData(Summary)[UnsafetyScoreEntitySummary::summaryName()];
  auto It = Data.find(F->Files[0]);
  ASSERT_NE(It, Data.end());
  const auto &File =
      static_cast<const UnsafetyScoreEntitySummary &>(*It->second);
  ASSERT_TRUE(File.FilePath);
  EXPECT_TRUE(StringRef(*File.FilePath).ends_with("input.cc"));
  UnsafetyScoreEntitySummary Expected;
  Expected.FilePath = File.FilePath;
  EXPECT_EQ(File, Expected);
  std::string USR = getFileEntityUSR(*File.FilePath);
  EXPECT_TRUE(StringRef(USR).starts_with("@ssaf@unsafety-score@file@"));
  EXPECT_EQ(USR.size(), FileEntityUSRPrefix.size() + 32);
  // The first 128 bits of the SHA-256 of the path.
  EXPECT_EQ(getFileEntityUSR(""),
            "@ssaf@unsafety-score@file@e3b0c44298fc1c149afbf4c8996fb924");
  EXPECT_EQ(getEntities(getIdTable(Summary)).at(EntityName(USR, "", {})),
            F->Files[0]);
  EXPECT_EQ(getLinkageTable(Summary).at(F->Files[0]).getLinkage(),
            EntityLinkageType::External);
}

TEST_F(UnsafetyScoreExtractorTest, SystemCodeIsCodeUnderTheRoots) {
  // Only `/sys` is a root. What clang calls a system header elsewhere (by
  // the pragma, -isystem, or a line marker) is scored; a file under the
  // root is system code however it is included, and so is an instantiation
  // of its templates, while one of the scored code's templates is scored.
  AST = tooling::buildASTFromCodeWithArgs(
      R"cpp(
#include "pragma.h"
#include <isys.h>
#include <near.h>
#include "plain.h"
struct Mine { int v; };
int useSys(Mine *m) { return sysGet(m).v; }
template <class T> T userGet(T *p) { return *p; }
int useUser(int *p) { return userGet(p); }
# 1 "/sys/marked.h" 3
inline int viaLineMarker(int *p) { return *p; }
)cpp",
      {"-std=c++20", "-I/proj", "-isystem/proj/isys", "-isystem/sysfake",
       "-I/sys"},
      "input.cc", "clang-tool", std::make_shared<PCHContainerOperations>(),
      tooling::getClangStripDependencyFileAdjuster(),
      {{"/proj/pragma.h", "#pragma clang system_header\n"
                          "inline int viaPragma(int *p) { return *p; }"},
       {"/proj/isys/isys.h", "inline int viaIsystem(int *p) { return *p; }"},
       {"/sysfake/near.h", "inline int nearRoot(int *p) { return *p; }"},
       {"/sys/plain.h", "inline int underRoot(int *p) { return *p; }\n"
                        "template <class T> T sysGet(T *p) { return *p; }"}});
  ASSERT_TRUE(AST);
  auto Extractor =
      makeTUSummaryExtractor(UnsafetyScoreEntitySummary::Name.str(), Builder);
  Extractor->HandleTranslationUnit(AST->getASTContext());
  for (StringRef Scored :
       {"viaPragma", "viaIsystem", "nearRoot", "viaLineMarker", "userGet"})
    EXPECT_THAT(withoutLocations(obligationsOf(Scored)),
                UnorderedElementsAre("null", "lifetime=exported:0"))
        << Scored.str();
  EXPECT_THAT(obligationsOf("underRoot"), IsEmpty());
  EXPECT_THAT(obligationsOf("sysGet"), IsEmpty());
  // The translation unit records the roots once, resolved, in its marker;
  // the other summaries do not.
  const TranslationUnitFacts *TU = translationUnitFacts();
  ASSERT_TRUE(TU);
  ASSERT_EQ(TU->SystemRoots.size(), 1u);
  EXPECT_TRUE(StringRef(TU->SystemRoots[0].Path).ends_with("sys"));
  EXPECT_EQ(TU->SystemRoots[0].Kind, SystemRootKind::Given);
  const UnsafetyScoreEntitySummary *S = summaryOf(declNamed("viaPragma"));
  ASSERT_TRUE(S);
  EXPECT_FALSE(S->TranslationUnit);
}

TEST_F(UnsafetyScoreExtractorTest, TranslationUnitsWithOnlySystemCode) {
  // A translation unit whose code is all system code still records its
  // roots.
  extract(R"cpp(
# 1 "only.h" 3
inline int sys(int *p) { return *p; }
# 2 "input.cc" 2
)cpp");
  EXPECT_THAT(obligationsOf("sys"), IsEmpty());
  const TranslationUnitFacts *TU = translationUnitFacts();
  ASSERT_TRUE(TU);
  EXPECT_EQ(TU->SystemRoots.size(), 1u);
  EXPECT_FALSE(TU->SignedOverflowDefined);
}

TEST_F(UnsafetyScoreExtractorTest, TranslationUnitsRecordWrapv) {
  // -fwrapv defines signed overflow: no Overflow obligation, and the
  // translation unit says so, for reports to note.
  extract("int add(int a, int b) { return a + b; }", {"-fwrapv"});
  EXPECT_THAT(obligationsOf("add"), IsEmpty());
  const TranslationUnitFacts *TU = translationUnitFacts();
  ASSERT_TRUE(TU);
  EXPECT_TRUE(TU->SignedOverflowDefined);
}

TEST_F(UnsafetyScoreExtractorTest, SmartPointersOfTheExtractionConfig) {
  llvm::SmallString<128> Path;
  int FD;
  ASSERT_FALSE(
      llvm::sys::fs::createTemporaryFile("unsafety-config", "yaml", FD, Path));
  {
    llvm::raw_fd_ostream OS(FD, /*shouldClose=*/true);
    OS << "version: 1\n"
          "never_null_pointers: [ \"lib::Ref\" ]\n"
          "trapped_pointers: [ \"lib::Checked\" ]\n"
          "nullable_pointers: [ \"lib::Ptr\", \"lib::Checked\" ]\n"
          "guardians: [ \"lib::protect\" ]\n";
  }
  Opts.UnsafetyConfig = std::string(Path);
  extract(R"cpp(
namespace lib {
template <class T> struct Ref { T *operator->() const; T *get() const; };
template <class T> struct Checked { T *operator->() const; T *get() const; };
template <class T> struct Ptr {
  Ptr(T *);
  Ptr &operator=(decltype(nullptr));
  T *operator->() const;
  explicit operator bool() const;
  bool operator!() const;
};
template <class T> Ptr<T> protect(T *);
} // namespace lib
struct N { int x; };
N *make();
int refs(lib::Ref<N> r, lib::Checked<N> c) { return r->x + r.get()->x + c->x; }
int checks(N *p) {
  lib::Ptr<N> x = make();
  if (!x) return 0;
  int a = x->x;
  x = nullptr;
  if (!p) return a;
  return a + x->x + lib::protect(p)->x;
}
int checkedFirst(lib::Checked<N> c) { if (!c.get()) return 0; return c->x; }
)cpp");
  llvm::sys::fs::remove(Path);
  // What the configuration decides names the class trusted, which the
  // summary locates.
  EXPECT_THAT(nullObligations(obligationsOf("refs")),
              UnorderedElementsAre("null@16:54=configured",
                                   "null@16:67=configured",
                                   "null@16:74=configured-trap"));
  const UnsafetyScoreEntitySummary *Refs = summaryOf(declNamed("refs"));
  ASSERT_TRUE(Refs);
  std::vector<std::string> Trusted;
  for (const TrustedDeclaration &D : Refs->TrustedDeclarations)
    Trusted.push_back(llvm::formatv("{0}@{1}:{2}", readableNameOf(D.Decl),
                                    D.At.Line, D.At.Column));
  EXPECT_THAT(Trusted,
              UnorderedElementsAre("lib::Ref@3:27", "lib::Checked@4:27"));
  EXPECT_THAT(nullObligations(obligationsOf("checks")),
              UnorderedElementsAre("null@20:12=known-non-null", "null@23:15",
                                   "null@23:36=known-non-null"));
  // A check wins, and then nothing is trusted.
  EXPECT_THAT(nullObligations(obligationsOf("checkedFirst")),
              ElementsAre("null@25:71=known-non-null"));
  EXPECT_THAT(summaryOf(declNamed("checkedFirst"))->TrustedDeclarations,
              IsEmpty());
  const TranslationUnitFacts *TU = translationUnitFacts();
  ASSERT_TRUE(TU);
  EXPECT_EQ(TU->ExtractionConfig.size(), 16u);
}

TEST_F(UnsafetyScoreExtractorTest, AllocatorsAndBoundariesOfTheConfig) {
  llvm::SmallString<128> Path;
  int FD;
  ASSERT_FALSE(
      llvm::sys::fs::createTemporaryFile("unsafety-config", "yaml", FD, Path));
  {
    llvm::raw_fd_ostream OS(FD, /*shouldClose=*/true);
    OS << "version: 1\n"
          "allocators: [ \"lib::allocate\" ]\n"
          "boundary_functions: [ \"lib::heap::*\" ]\n";
  }
  Opts.UnsafetyConfig = std::string(Path);
  extract(R"cpp(
namespace lib {
void *allocate(unsigned long);
void *other(unsigned long);
namespace heap {
int release(void *p) { return *static_cast<int *>(p); }
int free(void *p) { return release(p); }
}
}
int *a(unsigned long n) { return static_cast<int *>(lib::allocate(n)); }
int *b(unsigned long n) { return static_cast<int *>(lib::other(n)); }
int c(void *p) { return lib::heap::free(p); }
)cpp");
  llvm::sys::fs::remove(Path);
  // A cast of what an allocator returns is charged in the body.
  EXPECT_THAT(ofCategory(obligationsOf("a"), "cast"),
              ElementsAre(testing::Not(testing::HasSubstr("="))));
  EXPECT_THAT(ofCategory(obligationsOf("b"), "cast"),
              ElementsAre(testing::HasSubstr("=opaque:0")));
  // A boundary is summarized as any function, and noted as one: the
  // whole-program step charges its exports at its definition.
  EXPECT_THAT(obligationsOf("lib::heap::release"),
              UnorderedElementsAre("cast@6:32=exported:0", "null@6:31",
                                   "lifetime@6:31=exported:0"));
  EXPECT_THAT(callsOf("c"), ElementsAre("direct:lib::heap::free@12:25 "
                                        "0:forwards=0"));
  EXPECT_THAT(annotationsOf("lib::heap::release"),
              ElementsAre("boundary:this=trusted"));
  // It names the pattern matching it, for reports.
  EXPECT_EQ(summaryOf(declNamed("lib::heap::release"))
                ->Definition->Annotations.front()
                .Reason,
            "lib::heap::*");
  EXPECT_THAT(annotationsOf("c"), IsEmpty());
}

/// Writes \p Text to a temporary configuration file that \p Opts names, and
/// returns its path (empty if it cannot).
static std::string writeConfig(SSAFOptions &Opts, StringRef Text) {
  llvm::SmallString<128> Path;
  int FD;
  if (llvm::sys::fs::createTemporaryFile("unsafety-config", "yaml", FD, Path))
    return "";
  llvm::raw_fd_ostream OS(FD, /*shouldClose=*/true);
  OS << Text;
  Opts.UnsafetyConfig = std::string(Path);
  return std::string(Path);
}

TEST_F(UnsafetyScoreExtractorTest, FreshAllocationThroughALocal) {
  extract(R"cpp(
# 1 "system.h" 3
typedef unsigned long size_t;
extern "C" void *malloc(size_t);
void *operator new(size_t, void *p) noexcept;
# 6 "input.cc" 2
void *plain(size_t);
void take(int *&);
void read(int *);
struct T { int x; };
struct V {
  int *m_buffer;
  T *m_t;
  void allocate(size_t n, bool c) {
    int *newBuffer = nullptr;
    if (c)
      newBuffer = static_cast<int *>(malloc(n));
    else
      newBuffer = new int[n];
    if (!newBuffer)
      return;
    m_buffer = newBuffer;
  }
  void rehash(size_t n) {
    int *table = static_cast<int *>(malloc(n));
    m_buffer = table;
    read(table);
    [&] { read(table); }();
  }
  void cast(size_t n) {
    void *raw = malloc(n);
    m_buffer = static_cast<int *>(raw);
  }
  void placed() {
    void *mem = malloc(sizeof(T));
    m_t = new (mem) T;
  }
  void copied() {
    int *p = new int;
    int *q = p;
    m_buffer = q;
  }
  void sameBody() {
    int *p = new int;
    int *q = new int;
    take(q);
    m_buffer = p;
  }
  void sameBodyChanged() {
    int *p = new int;
    int *q = new int;
    take(q);
    m_buffer = q;
  }
  void reassigned(int *other) {
    int *p = new int;
    p = other;
    m_buffer = p;
  }
  void conditional(int *other, bool c) {
    int *p = new int;
    if (c)
      p = other;
    m_buffer = p;
  }
  void addressTaken() {
    int *p = new int;
    int **pp = &p;
    m_buffer = p;
  }
  void byReference() {
    int *p = new int;
    take(p);
    m_buffer = p;
  }
  void referenceBound() {
    int *p = new int;
    int *&r = p;
    m_buffer = p;
  }
  void assignmentBound(int *other) {
    int *p = new int;
    int *&r = (p = new int);
    r = other;
    m_buffer = p;
  }
  void incremented() {
    int *p = new int[2];
    ++p;
    m_buffer = p;
  }
  void shifted() {
    int *p = new int[2];
    p += 1;
    m_buffer = p;
  }
  void lambdaWrites(int *other) {
    int *p = new int;
    [&] { p = other; }();
    m_buffer = p;
  }
  void notAllocated(size_t n) {
    int *p = static_cast<int *>(plain(n));
    m_buffer = p;
  }
  void parameter(int *p) {
    p = new int;
    m_buffer = p;
  }
  void staticLocal() {
    static int *p = new int;
    m_buffer = p;
  }
  void cycle(int *other) {
    int *p = new int;
    int *q = p;
    p = q;
    q = other;
    m_buffer = p;
  }
};
)cpp");
  // A local only given fresh allocations (or null) holds one wherever it is
  // read: storing it lets nothing escape, through casts, a placement `new`
  // or a copy to another such local.
  for (const char *Name : {"V::allocate", "V::rehash", "V::cast", "V::placed",
                           "V::copied", "V::sameBody"})
    EXPECT_THAT(ofCategory(obligationsOf(Name), "escape"),
                ElementsAre(testing::HasSubstr("=fresh-allocation")))
        << Name;
  // A local given anything else, or that may change in another way (its
  // address taken, a reference bound to it or to its assignment, passed by
  // reference, incremented, assigned in a lambda), a parameter, a static
  // local, or one given only what is not known to be fresh, does not (the
  // store of `r = other` and of the static local's initializer are escapes
  // of their own).
  for (const char *Name :
       {"V::reassigned", "V::conditional", "V::addressTaken", "V::byReference",
        "V::referenceBound", "V::assignmentBound", "V::incremented",
        "V::shifted", "V::lambdaWrites", "V::notAllocated", "V::parameter",
        "V::staticLocal", "V::cycle", "V::sameBodyChanged"})
    EXPECT_THAT(
        ofCategory(obligationsOf(Name), "escape"),
        Contains(testing::AllOf(testing::HasSubstr("=into:this"),
                                testing::Not(testing::HasSubstr("fresh")))))
        << Name;
}

TEST_F(UnsafetyScoreExtractorTest, ConfiguredAllocationThroughALocal) {
  std::string Path =
      writeConfig(Opts, "version: 1\nallocators: [ \"lib::allocate\" ]\n");
  ASSERT_FALSE(Path.empty());
  extract(R"cpp(
namespace lib {
void *allocate(unsigned long);
}
struct V {
  int *m_buffer;
  void grow(unsigned long n) {
    int *newBuffer = static_cast<int *>(lib::allocate(n));
    m_buffer = newBuffer;
  }
};
)cpp");
  llvm::sys::fs::remove(Path);
  EXPECT_THAT(ofCategory(obligationsOf("V::grow"), "escape"),
              ElementsAre(testing::HasSubstr("=configured")));
}

TEST_F(UnsafetyScoreExtractorTest, OwnerTypesOfTheConfig) {
  std::string Path = writeConfig(
      Opts, "version: 1\nowner_types: [ \"lib::Ptr\", \"lib::Str\" ]\n");
  ASSERT_FALSE(Path.empty());
  extract(R"cpp(
namespace lib {
struct Impl { int x; };
template <class T> struct Ptr {
  T *get() const [[clang::lifetimebound]] { return m_ptr; }
  T *m_ptr;
};
template <class T> struct Weak {
  T *get() const [[clang::lifetimebound]] { return m_ptr; }
  T *m_ptr;
};
struct Str {
  int length() const { return m_impl->x; }
  Impl *m_impl;
};
} // namespace lib
int owned(const lib::Ptr<lib::Impl> &p) { return p.get()->x; }
int weak(const lib::Weak<lib::Impl> &w) { return w.get()->x; }
)cpp");
  llvm::sys::fs::remove(Path);
  // The configuration names the classes that keep what they point to alive
  // (an `Escapable` one, `WeakPtr` say, need not), as an annotation would.
  EXPECT_THAT(ownerInvariantObligations(),
              UnorderedElementsAre("lifetime@17:57 lib::Ptr<lib::Impl>",
                                   "lifetime@13:37 lib::Str"));
  // Unlike an annotation, it does not say they are not null: a smart
  // pointer (`WTF::RefPtr`, `WTF::String`) may hold null, even its own.
  EXPECT_THAT(withoutLocations(obligationsOf("lib::Str::length")),
              UnorderedElementsAre("null", "lifetime=owner-invariant"));
}

TEST_F(UnsafetyScoreExtractorTest, OwnersStoredAreNotEscapes) {
  std::string Path = writeConfig(
      Opts, "version: 1\nowner_types: [ \"lib::Ref\", \"lib::Str\" ]\n");
  ASSERT_FALSE(Path.empty());
  extract(R"cpp(
# 1 "system.h" 3
namespace std {
template <class T> struct default_delete { void operator()(T *) const; };
template <class T, class D = default_delete<T>> struct unique_ptr {
  unique_ptr();
  unique_ptr(T *);
  T *p;
  D d;
};
template <class T> struct shared_ptr { T *p; void *c; };
template <class T> struct weak_ptr { T *p; void *c; };
template <class T, class... A> unique_ptr<T> make_unique(A &&...);
template <class T, class... A> shared_ptr<T> make_shared(A &&...);
} // namespace std
void *operator new(unsigned long, void *) noexcept;
# 15 "input.cc"
namespace lib {
struct Impl { int *x; };
template <class T> struct Ref { T *m_ptr; };
template <class T> struct Weak { T *m_ptr; };
struct Str { Ref<Impl> m_impl; };
struct [[gsl::Pointer]] View { const char *data; };
} // namespace lib
struct Pair { lib::Str s; lib::Ref<lib::Impl> r; };
struct Mixed { lib::Str s; int *raw; };
struct WithView { lib::Str s; lib::View v; };
struct Pooled { void *pool; void operator()(int *) const; };
template <class T> struct [[gsl::Owner]] Box { T *p; };
struct [[gsl::Owner]] Buffer { char *data; };
lib::Str gs; lib::Ref<lib::Impl> gr; Pair gp; Buffer gb;
std::unique_ptr<lib::Impl> gu; std::shared_ptr<lib::Impl> gsp;
lib::Weak<lib::Impl> gw; std::weak_ptr<lib::Impl> gwp; lib::View gv;
Mixed gm; WithView gwv; std::unique_ptr<int, Pooled> gpu; Box<int *> gbi;
void str(lib::Str s) { gs = s; }
void ref(lib::Ref<lib::Impl> &&r) { gr = static_cast<lib::Ref<lib::Impl> &&>(r); }
void pair(Pair p) { gp = p; }
void buffer(Buffer b) { gb = b; }
void unique(std::unique_ptr<lib::Impl> u) { gu = u; }
void shared(std::shared_ptr<lib::Impl> s) { gsp = s; }
void weak(lib::Weak<lib::Impl> w) { gw = w; }
void stdWeak(std::weak_ptr<lib::Impl> w) { gwp = w; }
void view(lib::View v) { gv = v; }
void mixed(Mixed m) { gm = m; }
void withView(WithView w) { gwv = w; }
void deleter(std::unique_ptr<int, Pooled> u) { gpu = u; }
void elements(Box<int *> b) { gbi = b; }
void adopt(lib::Impl *p) { gu = std::unique_ptr<lib::Impl>(p); }
void adoptRef(lib::Impl *p) { gr = lib::Ref<lib::Impl>{p}; }
struct Setter {
  lib::Str m_s;
  Mixed m_m;
  void setS(const lib::Str &s) { m_s = s; }
  void setM(const Mixed &m) { m_m = m; }
};
template <class T> struct Vec {
  T *m_end;
  void append(const T &v) { new (m_end) T(v); }
};
void appendStr(Vec<lib::Str> &v, const lib::Str &s) { v.append(s); }
void appendPtr(Vec<int *> &v, int *p) { v.append(p); }
void made(int *p) { gu = std::make_unique<lib::Impl>(lib::Impl{p}); }
void madeCopy() { int x; lib::Impl i{&x}; gu = std::make_unique<lib::Impl>(i); }
void madeEmpty() { gu = std::make_unique<lib::Impl>(); }
std::shared_ptr<lib::Str> gss;
void madeOwned(lib::Str s) { gss = std::make_shared<lib::Str>(s); }
)cpp");
  llvm::sys::fs::remove(Path);
  // An owner class (of the configuration, annotated, or a standard smart
  // pointer), or what holds only owners, keeps alive what it points to:
  // storing it, copied or moved, lets no pointer escape. The store is an
  // Escape obligation the owner invariant discharges, one per store.
  for (const char *Name :
       {"str", "ref", "pair", "buffer", "unique", "shared", "Setter::setS",
        "Vec<lib::Str>::append", "madeOwned"})
    EXPECT_THAT(ofCategory(obligationsOf(Name), "escape"),
                ElementsAre(testing::EndsWith("=owner-invariant")))
        << Name;
  // It names the outermost owner class, the first of an aggregate; a
  // standard smart pointer names none.
  EXPECT_THAT(ownerInvariantObligations(),
              UnorderedElementsAre(
                  "escape@35:27 lib::Str", "escape@36:40 lib::Ref<lib::Impl>",
                  "escape@37:24 lib::Str", "escape@38:28 Buffer",
                  "escape@39:48 std", "escape@40:49 std",
                  "escape@53:38 lib::Str", "escape@58:29 lib::Str",
                  "escape@66:34 lib::Str"));
  // Not a weak pointer, a view, a raw pointer beside an owner, a deleter
  // holding a pointer, the elements of an annotated class template (a
  // container), nor the raw pointer a smart pointer adopts or what a
  // standard factory constructs its object from.
  for (const char *Name :
       {"weak", "stdWeak", "view", "mixed", "withView", "deleter", "elements",
        "adopt", "adoptRef", "Setter::setM", "Vec<int *>::append", "made",
        "madeCopy"})
    EXPECT_THAT(
        ofCategory(obligationsOf(Name), "escape"),
        ElementsAre(testing::Not(testing::EndsWith("=owner-invariant"))))
        << Name;
  // A factory given nothing stores nothing.
  EXPECT_THAT(ofCategory(obligationsOf("madeEmpty"), "escape"), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, GcManagedTypesOfTheConfig) {
  std::string Path = writeConfig(Opts, "version: 1\n"
                                       "gc_managed_types: [ \"gc::Cell\" ]\n");
  ASSERT_FALSE(Path.empty());
  extract(R"cpp(
namespace gc {
struct Cell { int x; };
struct Object : Cell { int y; };
template <class T> struct Typed : Object {};
struct Handle { Cell *get() const [[clang::lifetimebound]]; ~Handle(); };
} // namespace gc
struct Plain { int x; };
struct PHandle { Plain *get() const [[clang::lifetimebound]]; ~PHandle(); };
gc::Cell *global;
void take(gc::Cell *);
void takeVoid(const void *);
void takeRef(gc::Object &);
void takePtrRef(gc::Cell *&);
void takePlain(Plain *);
int deref(gc::Object *o) { return o->x + (*o).y; }
int derived(gc::Typed<int> *t) { return t->x; }
int casted(void *p) { return static_cast<gc::Object *>(p)->y; }
int plain(Plain *p) { return p->x; }
void store(gc::Cell *c) { global = c; }
void pass(gc::Object *o, Plain *p) { take(o); takeVoid(o); takeRef(*o); takePlain(p); }
void passOn(gc::Cell *c) { takePtrRef(c); }
void (*fp)(gc::Cell *);
void indirect(gc::Cell *c) { fp(c); }
int afterScope() { gc::Cell *c; { gc::Handle h; c = h.get(); } return c->x; }
int plainAfterScope() { Plain *c; { PHandle h; c = h.get(); } return c->x; }
namespace std {
template <class T> struct vector {
  vector(); ~vector();
  T *data();
  T &operator[](unsigned long);
  void push_back(const T &);
};
} // namespace std
int elementRef(std::vector<gc::Cell *> &v) {
  gc::Cell *&r = v[0]; v.push_back(nullptr); return r->x;
}
int elementPtr(std::vector<gc::Cell *> &v) {
  gc::Cell **p = v.data(); v.push_back(nullptr); return (*p)->x;
}
int interior(gc::Object *o) { int *q = &o->y; return *q; }
)cpp",
          LifetimeSafetyArgs);
  llvm::sys::fs::remove(Path);
  // The collector keeps a cell (or an object of a derived class, a cast's
  // result too) alive: its dereferences' Lifetime obligations are
  // discharged and not exported; the Null and Cast obligations stay.
  EXPECT_THAT(withoutLocations(lifetimes(obligationsOf("deref"))),
              ElementsAre("lifetime=gc-managed", "lifetime=gc-managed"));
  EXPECT_THAT(withoutLocations(obligationsOf("derived")),
              UnorderedElementsAre("null", "lifetime=gc-managed"));
  EXPECT_THAT(
      withoutLocations(obligationsOf("casted")),
      UnorderedElementsAre("null", "cast=exported:0", "lifetime=gc-managed"));
  // Not another class.
  EXPECT_THAT(withoutLocations(obligationsOf("plain")),
              UnorderedElementsAre("null", "lifetime=exported:0"));
  // Storing a cell still escapes.
  EXPECT_THAT(withoutLocations(obligationsOf("store")),
              ElementsAre("escape=exported:0"));
  // Passing a cell, whatever the parameter, or the object a reference
  // designates, or one a reference to a pointer passes.
  EXPECT_THAT(unresolvedOf("pass"),
              ElementsAre("take:0=pointer,live:gc-managed",
                          "takeVoid:0=pointer,live:gc-managed",
                          "takeRef:0=reference,live:gc-managed",
                          "takePlain:0=pointer"));
  EXPECT_THAT(unresolvedOf("passOn"),
              ElementsAre("takePtrRef:0=reference,live:gc-managed"));
  EXPECT_THAT(unresolvedOf("indirect"),
              ElementsAre("indirect:0=pointer,live:gc-managed"));
  // A use the lifetime safety analysis reports dangling is discharged too.
  EXPECT_THAT(
      withoutLocations(lifetimes(obligationsOf("afterScope"))),
      UnorderedElementsAre("lifetime=gc-managed", "lifetime=gc-managed"));
  EXPECT_THAT(reportedOf("afterScope"), testing::SizeIs(1));
  EXPECT_THAT(withoutLocations(lifetimes(obligationsOf("plainAfterScope"))),
              UnorderedElementsAre("lifetime", "lifetime"));
  // Not a use of a pointer to a cell loaded from storage the borrow is of
  // (an element of the vector, which push_back frees); its dereference is.
  EXPECT_THAT(withoutLocations(lifetimes(obligationsOf("elementRef"))),
              UnorderedElementsAre("lifetime", "lifetime=gc-managed"));
  EXPECT_THAT(reportedOf("elementRef"), testing::SizeIs(1));
  EXPECT_THAT(withoutLocations(lifetimes(obligationsOf("elementPtr"))),
              testing::Contains("lifetime"));
  EXPECT_THAT(reportedOf("elementPtr"), testing::SizeIs(1));
  // Nor a pointer into a cell (`o->y` dereferences the cell; `*q` is
  // exported, as any part of what a parameter points to).
  EXPECT_THAT(
      withoutLocations(lifetimes(obligationsOf("interior"))),
      UnorderedElementsAre("lifetime=gc-managed", "lifetime=exported:0"));
}

TEST_F(UnsafetyScoreExtractorTest, StaticStorageTypesOfTheConfig) {
  std::string Path =
      writeConfig(Opts, "version: 1\n"
                        "static_storage_types: [ lib::Lit, lib::SpanLit ]\n"
                        "static_storage_wrappers:\n"
                        "  - lib::operator\"\"_sl\n");
  ASSERT_FALSE(Path.empty());
  extract(R"cpp(
struct [[gsl::Pointer]] View { const char *b, *e; };
namespace lib {
struct Lit {
  const char *p;
  const char *characters() const { return p; }
  operator const char *() const { return p; }
  View span() const { return {p, p}; }
};
} // namespace lib
struct Other { const char *p; const char *characters() const { return p; } };
const char *global;
View globalView;
lib::Lit globalLit;
void use(const char *);
void useView(View);
void chars(lib::Lit l) { global = l.characters(); }
void conv(lib::Lit l) { global = l; }
void field(const lib::Lit &l) { global = l.p; }
void through(const lib::Lit *l) { global = l->characters(); }
void local() { lib::Lit l{"abc"}; global = l.characters(); }
void temporary() { global = lib::Lit{"abc"}.characters(); }
void view(lib::Lit l) { globalView = l.span(); }
void copy(lib::Lit l) { globalLit = l; }
void pass(lib::Lit l) { use(l.characters()); useView(l.span()); }
void other(Other o) { global = o.characters(); }
void into(lib::Lit &l, const char *q) { l.p = q; }
namespace lib {
struct Box { const char *p; };
struct SpanLit {
  View v;
  Box make() const;
};
SpanLit operator""_sl(const char *, unsigned long);
} // namespace lib
using lib::operator""_sl;
lib::Box globalBox;
void sinkSpan(lib::SpanLit);
void made(lib::SpanLit l) { globalBox = l.make(); }
void literal() { sinkSpan("abc"_sl); }
)cpp");
  llvm::sys::fs::remove(Path);
  // What is obtained from a Lit, wherever it is, points to static storage.
  for (StringRef F :
       {"chars", "conv", "field", "local", "temporary", "view", "copy"})
    EXPECT_THAT(withoutLocations(obligationsOf(F)),
                ElementsAre("escape=static-storage"))
        << F.str();
  // Through a pointer to it too, which is dereferenced.
  EXPECT_THAT(withoutLocations(obligationsOf("through")),
              UnorderedElementsAre("escape=static-storage", "null",
                                   "lifetime=exported:0"));
  EXPECT_THAT(callsOf("pass"),
              ElementsAre(testing::HasSubstr("0:live:static,static"),
                          testing::HasSubstr("0:live:static,static")));
  // Not what is obtained from another class, nor what is stored into one.
  EXPECT_THAT(withoutLocations(obligationsOf("other")),
              ElementsAre("escape=opaque:0"));
  EXPECT_THAT(withoutLocations(obligationsOf("into")),
              ElementsAre("escape=exported:1"));
  // Nor another object a member function makes.
  EXPECT_THAT(withoutLocations(obligationsOf("made")),
              ElementsAre("escape=opaque:0"));
  // What a static storage wrapper makes of a literal holds no pointers,
  // more than the type says (it holds a view): what a callee that is not
  // known loads through it is decided too.
  const UnsafetyScoreEntitySummary *Literal = summaryOf(declNamed("literal"));
  ASSERT_TRUE(Literal);
  const CallSite *Sink = nullptr;
  for (const CallSite &C : Literal->Calls)
    if (C.Callee && nameOf(*C.Callee) == "sinkSpan")
      Sink = &C;
  ASSERT_TRUE(Sink);
  ASSERT_THAT(Sink->Arguments, testing::SizeIs(1));
  EXPECT_EQ(Sink->Arguments[0].Opaque, Mechanism::StaticStorage);
}

TEST_F(UnsafetyScoreExtractorTest, StaticStorageTypesInGenericLambdas) {
  // A variable of the function used in a generic lambda is traced through
  // the lambda's template, where the capture of a lambda in it is
  // initialized by an expression of no type (a ParenListExpr).
  std::string Path =
      writeConfig(Opts, "version: 1\nstatic_storage_types: [ lib::Lit ]\n");
  ASSERT_FALSE(Path.empty());
  extract(R"cpp(
template <class T, class F> int use(T, F);
int deref(int *p) {
  int *areas = p;
  auto g = [&](auto pred) { return use(areas, [pred] { return pred(); }); };
  return *areas;
}
)cpp");
  llvm::sys::fs::remove(Path);
  // The use in the lambda may change `areas`: it is the function's own.
  EXPECT_THAT(withoutLocations(obligationsOf("deref")),
              UnorderedElementsAre("null", "lifetime"));
}

TEST_F(UnsafetyScoreExtractorTest, TranslationUnitsWithErrors) {
  // A translation unit with errors is scored but for the code in error.
  extract(R"cpp(
int deref(int *p) { return *p; }
void bad() { undeclared(); }
)cpp");
  EXPECT_THAT(withoutLocations(obligationsOf("deref")),
              UnorderedElementsAre("null", "lifetime=exported:0"));
  EXPECT_TRUE(translationUnitFacts());
}

TEST_F(UnsafetyScoreExtractorTest, TranslationUnitsWithFatalErrors) {
  // One with a fatal error (a header not found), whose AST Sema stopped
  // building, is not scored at all.
  extract(R"cpp(
#include "missing.h"
int deref(int *p) { return *p; }
)cpp");
  EXPECT_FALSE(summaryOf(declNamed("deref")));
  EXPECT_FALSE(translationUnitFacts());
}

TEST_F(UnsafetyScoreExtractorTest,
       FunctionsSystemCodeDeclaresAndTheProjectDefines) {
  // `/sys/lib.h` declares `libfn`, which the project defines: it is the
  // project's at every call, before its definition as after. `Holder::set`
  // it declares and this translation unit does not define is modeled as the
  // library, which only models what the holders of the standard library
  // store: nothing.
  AST = tooling::buildASTFromCodeWithArgs(
      R"cpp(
#include "lib.h"
int before(int *q) { return libfn(q); }
int libfn(int *p) { return p[3]; }
int after(int *q) { return libfn(q); }
Holder g;
void keep(int *p) { g.set(p); }
)cpp",
      {"-std=c++20", "-I/sys"}, "input.cc", "clang-tool",
      std::make_shared<PCHContainerOperations>(),
      tooling::getClangStripDependencyFileAdjuster(),
      {{"/sys/lib.h", "int libfn(int *p);\n"
                      "struct Holder { int *P; void set(int *p); };"}});
  ASSERT_TRUE(AST);
  auto Extractor =
      makeTUSummaryExtractor(UnsafetyScoreEntitySummary::Name.str(), Builder);
  Extractor->HandleTranslationUnit(AST->getASTContext());
  EXPECT_THAT(
      withoutLocations(obligationsOf("libfn")),
      UnorderedElementsAre("null", "bounds=exported:0", "lifetime=exported:0"));
  EXPECT_THAT(callsOf("before"), ElementsAre("direct:libfn@3:29 0:forwards=0"));
  EXPECT_THAT(callsOf("after"), ElementsAre("direct:libfn@5:28 0:forwards=0"));
  EXPECT_THAT(obligationsOf("keep"), IsEmpty());
  EXPECT_THAT(callsOf("keep"), IsEmpty());
}

/// Arguments compiling the code as Objective-C++, with ARC if \p ARC.
static std::vector<std::string> objCArgs(bool ARC) {
  std::vector<std::string> Args = {
      "-std=c++20", "-x", "objective-c++", "-target", "arm64-apple-macosx14.0",
      "-fblocks"};
  if (ARC)
    Args.push_back("-fobjc-arc");
  return Args;
}

/// Mocks of Objective-C and Core Foundation declarations.
constexpr const char *ObjCMocks = R"cpp(
@interface NSObject
@end
@interface Foo : NSObject {
@public
  int ivar;
}
@end
typedef const struct __attribute__((objc_bridge(id))) __CFString *CFStringRef;
Foo *make();
CFStringRef makeCF();
void sink(Foo *);
void sinkCF(CFStringRef);
void sinkBlock(void (^)(void));
)cpp";

TEST_F(UnsafetyScoreExtractorTest, ObjCArcRetains) {
  extract(std::string(ObjCMocks) + R"cpp(
__weak Foo *weakGlobal;
__unsafe_unretained Foo *rawGlobal;
struct Holder { Foo *field; };
int strong(Foo *f) { return f->ivar; }
int weak() { return weakGlobal ? 1 : 0; }
void storeWeak(Foo *f) { weakGlobal = f; }
void storeRaw(Foo *f) { rawGlobal = f; }
void storeField(Holder &h) { h.field = make(); }
int raw(__unsafe_unretained Foo *f) { return f->ivar; }
void out(Foo *__autoreleasing *o) { *o = make(); }
void bridged() { sink((__bridge Foo *)(const void *)makeCF()); }
void pass(void (^b)(void)) { sink(make()); sinkBlock(b); sinkCF(makeCF()); }
)cpp",
          objCArgs(/*ARC=*/true));
  // Retained: discharged by ARC; its Null obligation stays.
  EXPECT_THAT(withoutLocations(obligationsOf("strong")),
              ElementsAre("null", "lifetime=objc-arc"));
  EXPECT_THAT(withoutLocations(obligationsOf("storeWeak")),
              ElementsAre("escape=objc-arc"));
  EXPECT_THAT(withoutLocations(obligationsOf("storeField")),
              ElementsAre("escape=objc-arc"));
  // Into what a C pointer points to.
  EXPECT_THAT(withoutLocations(obligationsOf("out")),
              ElementsAre("escape=objc-arc", "null", "lifetime=exported:0"));
  // `__unsafe_unretained` storage is not retained: what is stored escapes,
  // and a read of it is charged (here exported to the callers), but not
  // the dereference of what ARC then holds.
  EXPECT_THAT(withoutLocations(obligationsOf("storeRaw")),
              ElementsAre("escape=exported:0"));
  EXPECT_THAT(withoutLocations(obligationsOf("raw")),
              ElementsAre("null", "lifetime=objc-arc", "lifetime=exported:0"));
  // What a callee that is not known may do with an object, a block and a
  // Core Foundation pointer: ARC keeps the object and the block alive.
  EXPECT_THAT(unresolvedOf("pass"),
              ElementsAre("sink:0=object,live:objc-arc",
                          "sinkBlock:0=pointer,live:objc-arc",
                          "sinkCF:0=pointer,if:webkit-retained"));
  // `__bridge` of a C pointer is charged; ARC retains what it makes.
  EXPECT_THAT(withoutLocations(obligationsOf("bridged")),
              ElementsAre("lifetime"));
  EXPECT_THAT(unresolvedOf("bridged"),
              ElementsAre("sink:0=object,live:objc-arc"));
}

TEST_F(UnsafetyScoreExtractorTest, ObjCWithoutArc) {
  extract(std::string(ObjCMocks) + R"cpp(
Foo *global;
int deref(Foo *f) { return f->ivar; }
int local() { Foo *f = make(); return f->ivar; }
void store(Foo *f) { global = f; }
void pass() { sink(make()); }
int use(Foo *f) { sink(nullptr); return f->ivar; }
void caller() { use(make()); }
)cpp",
          objCArgs(/*ARC=*/false));
  // Raw pointers, which WebKit's Unretained checkers would protect.
  EXPECT_THAT(withoutLocations(obligationsOf("deref")),
              ElementsAre("null", "lifetime=exported:0"));
  EXPECT_THAT(withoutLocations(obligationsOf("local")),
              ElementsAre("null", "lifetime?if:webkit-retained"));
  EXPECT_THAT(withoutLocations(obligationsOf("store")),
              ElementsAre("escape=exported:0"));
  EXPECT_THAT(unresolvedOf("pass"),
              ElementsAre("sink:0=object,if:webkit-retained"));
  EXPECT_THAT(callsOf("caller"),
              ElementsAre("direct:use@22:17 0:if:webkit-retained"));
}

/// Mocks of WebKit's RetainPtr, as the WebKit checkers recognize it.
constexpr const char *RetainPtrMocks = R"cpp(
template <typename T> struct RetainPtr {
  RetainPtr(T p);
  ~RetainPtr();
  T get() const { return t; }
  T t;
};
template <typename T> RetainPtr<T> retainPtr(T);
template <typename T> RetainPtr<T> adoptNS(T);
void sinkRetained(RetainPtr<Foo *>);
)cpp";

TEST_F(UnsafetyScoreExtractorTest, WebKitRetained) {
  extract(std::string(ObjCMocks) + RetainPtrMocks + R"cpp(
void guarded() {
  RetainPtr<Foo *> p = make();
  sink(p.get());
  sinkRetained(retainPtr(make()));
}
void cf() { sinkCF(makeCF()); }
)cpp",
          objCArgs(/*ARC=*/false));
  // The argument of a guardian (the constructor, `retainPtr`), what a
  // RetainPtr local variable holds. A RetainPtr holds a raw pointer, an
  // object (no Bounds).
  EXPECT_THAT(unresolvedOf("guarded"),
              ElementsAre("RetainPtr<Foo *>::RetainPtr:0=object,if:webkit-"
                          "retained",
                          "RetainPtr<Foo *>::RetainPtr:this=reference,own",
                          "sink:0=object,if:webkit-retained",
                          "sinkRetained:0=object",
                          "retainPtr:0=object,if:webkit-retained"));
  EXPECT_THAT(unresolvedOf("cf"),
              ElementsAre("sinkCF:0=pointer,if:webkit-retained"));
  // Under ARC, the family is about Core Foundation types only.
  extract(std::string(ObjCMocks) + R"cpp(
void cf() { sinkCF(makeCF()); }
void obj() { Foo *f = make(); sink(f); }
)cpp",
          objCArgs(/*ARC=*/true));
  EXPECT_THAT(unresolvedOf("cf"),
              ElementsAre("sinkCF:0=pointer,if:webkit-retained"));
  EXPECT_THAT(unresolvedOf("obj"), ElementsAre("sink:0=object,live:objc-arc"));
}

} // namespace
