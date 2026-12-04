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
  /// "=mechanism" when the obligation is discharged (or "=opaque" and
  /// "=contract" for those exported so, and ":param" when it is exported for
  /// a parameter, ":this" for the implicit object), and by "?if:mechanism" or
  /// "?suppressed-if:mechanism" for each conditional mechanism.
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
      Str += (C.Suppressed ? "?suppressed-if:" : "?if:") + toString(C.By).str();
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

  /// \returns the obligations of \p D as obligationsOf(StringRef) does.
  /// \returns the obligations of the calls of \p Name whose callee may have
  /// no definition in the link unit (CallSite::IfUnresolved), each as
  /// "callee:" and the obligation, its ordinal counted from
  /// UnresolvedOrdinalBase.
  /// \returns the annotations of the definition of \p Name, as
  /// "kind:param@line:column=check".
  std::vector<std::string> annotationsOf(StringRef Name) {
    std::vector<std::string> Result;
    if (const UnsafetyScoreEntitySummary *S = summaryOf(declNamed(Name)))
      if (S->Definition)
        for (const CheckedAnnotation &A : S->Definition->Annotations)
          Result.push_back(toString(A.Kind).str() + ":" + paramString(A.Param) +
                           "@" + std::to_string(A.At.Line) + ":" +
                           std::to_string(A.At.Column) + "=" +
                           toString(A.Check).str());
    return Result;
  }

  std::vector<std::string> unresolvedOf(StringRef Name) {
    std::vector<std::string> Result;
    if (const UnsafetyScoreEntitySummary *S = summaryOf(declNamed(Name)))
      for (const CallSite &C : S->Calls)
        for (Obligation O : C.IfUnresolved) {
          O.Ordinal -= UnresolvedOrdinalBase;
          Result.push_back((C.Callee ? nameOf(*C.Callee) : "") + ":" +
                           toTestString(O));
        }
    return Result;
  }

  /// \returns the obligations of the entity named \p Name (those of its
  /// unresolved calls too) that trust a declaration unchecked
  /// (Mechanism::UncheckedAnnotation), or the `lifetimebound` annotations of
  /// a callee (Mechanism::LifetimeBound, or an Argument export relying on
  /// them), as "category@line:column" followed by the declaration they
  /// trust, as the summary records it (TrustedDeclarations):
  /// "name@line:column".
  std::vector<std::string> trustsOf(StringRef Name) {
    std::vector<std::string> Result;
    const UnsafetyScoreEntitySummary *S = summaryOf(declNamed(Name));
    if (!S)
      return Result;
    auto Add = [&](const Obligation &O) {
      if (O.By != Mechanism::UncheckedAnnotation &&
          O.By != Mechanism::LifetimeBound &&
          !(O.By == Mechanism::Exported && O.Trusts))
        return;
      std::string Decl = "?";
      for (const TrustedDeclaration &D : S->TrustedDeclarations)
        if (O.Trusts && D.Decl == *O.Trusts)
          Decl = llvm::formatv("{0}@{1}:{2}", D.Name, D.At.Line, D.At.Column);
      Result.push_back(llvm::formatv("{0}@{1}:{2} {3}", toString(O.Category),
                                     O.Line, O.Column, Decl));
    };
    llvm::for_each(S->Obligations, Add);
    for (const CallSite &C : S->Calls)
      llvm::for_each(C.IfUnresolved, Add);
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
  /// followed by "#ordinal" when it is not zero, by " contract:" and the
  /// obligation charging the contract of the callee if there is one, and by
  /// " param:facts" for each argument about which something is known, where
  /// the facts are a comma-separated list of "non-null" or "null-trapped",
  /// "live", "if:mechanism" (or "suppressed-if:mechanism"), "static" and
  /// "forwards=k" (with "this" for the implicit object).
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
      if (C.ContractOrdinal)
        for (const Obligation &O : S->Obligations)
          if (O.Category == ObligationCategory::Bounds && O.File == C.File &&
              O.Line == C.Line && O.Column == C.Column &&
              O.Ordinal == *C.ContractOrdinal)
            Str += " contract:" + toTestString(O);
      for (const CallArgument &A : C.Arguments) {
        std::vector<std::string> Facts;
        if (A.Lifetime == Mechanism::LifetimeSafety)
          Facts.push_back("live");
        else if (A.Lifetime == Mechanism::StaticStorage)
          Facts.push_back("live:static");
        for (const ConditionalVerdict &V : A.Conditional)
          Facts.push_back((V.Suppressed ? "suppressed-if:" : "if:") +
                          toString(V.By).str());
        if (A.Escape == Mechanism::StaticStorage)
          Facts.push_back("static");
        if (A.Into == Mechanism::OwnStorage)
          Facts.push_back("own");
        if (A.Forwards)
          Facts.push_back("forwards=" + paramString(*A.Forwards));
        Str += " " + paramString(A.Param) + ":" + llvm::join(Facts, ",");
      }
      Result.push_back(Str);
    }
    return Result;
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

  /// \returns the declaration \p Id stands for in what nullability relies
  /// on: "f(p)" for the parameter p of f, "f()" for f, the qualified name of
  /// a variable or a field.
  std::string nullabilityDeclOf(EntityId Id) {
    using namespace ast_matchers;
    auto &Entities = getEntities(getIdTable(Summary));
    auto Is = [&](std::optional<EntityName> EN) {
      if (!EN)
        return false;
      auto It = Entities.find(*EN);
      return It != Entities.end() && It->second == Id;
    };
    for (const auto &M : match(
             namedDecl(anyOf(functionDecl(), varDecl(), fieldDecl())).bind("d"),
             AST->getASTContext())) {
      const auto *D = M.getNodeAs<NamedDecl>("d");
      if (const auto *FD = dyn_cast<FunctionDecl>(D)) {
        if (Is(getEntityName(FD)))
          return FD->getQualifiedNameAsString() + "()";
        continue;
      }
      if (const auto *P = dyn_cast<ParmVarDecl>(D)) {
        if (const auto *FD = dyn_cast<FunctionDecl>(P->getDeclContext());
            FD && Is(getEntityName(P)))
          return FD->getQualifiedNameAsString() + "(" + P->getName().str() +
                 ")";
        continue;
      }
      if (Is(getEntityName(D)))
        return D->getQualifiedNameAsString();
    }
    return "?";
  }

  /// \returns how the entity named \p Name sees declarations
  /// (UnsafetyScoreEntitySummary::Views: those that declare something
  /// non-null), as "declaration=shape@line:column" where it is declared.
  std::vector<std::string> viewsOf(StringRef Name) {
    std::vector<std::string> Result;
    if (const UnsafetyScoreEntitySummary *S = summaryOf(declNamed(Name)))
      for (const NullabilityView &V : S->Views) {
        std::string Str = nullabilityDeclOf(V.Decl) + "=" + V.Shape;
        if (V.At)
          Str += llvm::formatv("@{0}:{1}", V.At->Line, V.At->Column).str();
        Result.push_back(std::move(Str));
      }
    return Result;
  }

  /// \returns how the translation unit sees declarations
  /// (TranslationUnitFacts::Views), as "declaration=shape".
  std::vector<std::string> translationUnitViews() {
    std::vector<std::string> Result;
    if (const TranslationUnitFacts *TU = translationUnitFacts())
      for (const NullabilityView &V : TU->Views)
        Result.push_back(nullabilityDeclOf(V.Decl) + "=" + V.Shape);
    return Result;
  }

  /// \returns the obligations of the entity named \p Name that rely on
  /// declarations (Obligation::Assumes), as "line:column " followed by
  /// them, sorted and separated by commas.
  std::vector<std::string> assumesOf(StringRef Name) {
    std::vector<std::string> Result;
    if (const UnsafetyScoreEntitySummary *S = summaryOf(declNamed(Name)))
      for (const Obligation &O : S->Obligations) {
        if (O.Assumes.empty())
          continue;
        std::vector<std::string> Decls;
        for (EntityId Id : O.Assumes)
          Decls.push_back(nullabilityDeclOf(Id));
        llvm::sort(Decls);
        Result.push_back(llvm::formatv("{0}:{1} {2}", O.Line, O.Column,
                                       llvm::join(Decls, ","))
                             .str());
      }
    return Result;
  }

  /// \returns FunctionDefinition::TrustedParams of the function \p Name.
  std::vector<unsigned> trustedParamsOf(StringRef Name) {
    const UnsafetyScoreEntitySummary *S = summaryOf(declNamed(Name));
    if (!S || !S->Definition)
      return {};
    return S->Definition->TrustedParams;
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
  /// trust (Obligation::Trusts).
  std::vector<std::string> ownerInvariantObligations() {
    std::vector<std::string> Result;
    for (const auto &[Id, S] :
         getData(Summary)[UnsafetyScoreEntitySummary::summaryName()])
      for (const Obligation &O :
           static_cast<const UnsafetyScoreEntitySummary &>(*S).Obligations) {
        EXPECT_EQ(trustsAnnotation(O.By), O.Trusts.has_value());
        if (O.By == Mechanism::OwnerInvariant)
          Result.push_back(
              llvm::formatv("{0}@{1}:{2} {3}", toString(O.Category), O.Line,
                            O.Column, O.Trusts ? classNameOf(*O.Trusts) : "?")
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
  EXPECT_THAT(obligationsOf("arith"),
              UnorderedElementsAre("bounds@3:9=exported:0",
                                   "bounds@4:3=exported:0",
                                   "bounds@5:5=exported:0", "bounds@6:12"));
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
  // convert: they are exported (see CastsOfParametersAreExported).
  EXPECT_THAT(obligationsOf("casts"),
              UnorderedElementsAre("cast@5:9=exported:0", "cast@6:9=exported:2",
                                   "cast@7:9=exported:1", "cast@8:9=exported:1",
                                   "cast@9:9=opaque:3", "cast@16:9=exported:2",
                                   "null@16:26", "lifetime@16:26=exported:2"));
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
    if ((U.ReadableName == "tmpl" || U.ReadableName == "Box::get") &&
        U.Definition)
      Visibilities.insert(U.ReadableName + "@" +
                          std::to_string(U.Definition->Line) + " " +
                          toString(U.Definition->Vis).str());
  }
  EXPECT_EQ(Visibilities, (std::multiset<std::string>{"Box::get@6 discardable",
                                                      "tmpl@3 discardable",
                                                      "tmpl@4 external"}));
}

TEST_F(UnsafetyScoreExtractorTest, ReadableNames) {
  // Names without template arguments (even nested classes) or parameters,
  // with the file of entities with internal linkage.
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
    std::string &Info = Names[U.ReadableName];
    Info = U.Internal ? "internal" : "external";
    EXPECT_TRUE(U.NameFile) << U.ReadableName;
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
                {"WebCore::versioned", "external"},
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
              UnorderedElementsAre("null@3:17", "lifetime@3:17=opaque:0"));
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
                                   "null@4:11#1", "null@4:24", "overflow@4:20",
                                   "escape@4:23=exported:1"));
}

TEST_F(UnsafetyScoreExtractorTest, OverloadedArrowAndStaticMembers) {
  extract(R"cpp(
struct T { int m; static int s; };
struct Ptr { T *operator->(); };
int arrow(Ptr p, T *t) {
  return p->m + t->s;
}
)cpp");
  // The overloaded `->` only returns a pointer, which `p->m` dereferences;
  // naming a static member through a pointer does not access the object.
  EXPECT_THAT(obligationsOf("arrow"),
              UnorderedElementsAre("overflow@5:15", "null@5:11",
                                   "lifetime@5:11=opaque"));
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
                  "null@8:12=known-non-null", "lifetime@8:12=opaque",
                  "null@10:12=known-non-null", "lifetime@10:12", "null@12:12",
                  "lifetime@12:12", "null@14:15", "lifetime@14:15=opaque"));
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
              UnorderedElementsAre("null@9:12", "lifetime@9:12=opaque:0",
                                   "null@12:12", "lifetime@12:12=opaque:1",
                                   "null@14:15", "lifetime@14:15=opaque:2",
                                   "null@14:24", "lifetime@14:24=opaque:2"));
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
void soundness(int *p, int *q, int *r, S *s, int *volatile v, void *buf) {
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
  use(r = &x, *r);
  int *w = &weak;
  *w = 1;
  int *n = new (buf) int;
  *n = 1;
}
)cpp");
  // None of these pointers is known to be non-null where it is dereferenced.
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
  // value, a global; a field of a field.
  EXPECT_THAT(nullObligations(obligationsOf("fields")),
              UnorderedElementsAre(
                  "null@13:9", "null@13:24=known-non-null",
                  "null@13:30=known-non-null", "null@14:28=known-non-null",
                  "null@15:26=known-non-null", "null@16:16=known-non-null",
                  "null@17:9=known-non-null", "null@17:15",
                  "null@17:30=known-non-null", "null@17:36=known-non-null",
                  "null@17:42=known-non-null"));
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
  // A call, a store to a field of the same type (of any class) or through a
  // pointer, and reassigning the base forget the check of `pp->next`; a
  // store of an `int` and a call of a `const` function do not. A store to a
  // field does not change a variable.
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
                  "null@17:9=known-non-null",
                  // `pp->next->`.
                  "null@13:55=known-non-null", "null@13:61=known-non-null",
                  // `g->` after `q->next = q`.
                  "null@16:31=known-non-null"));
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
  for (const std::string &O : nullObligations(obligationsOf("lambda")))
    EXPECT_THAT(O, testing::Not(testing::HasSubstr("known-non-null")));
}

TEST_F(UnsafetyScoreExtractorTest,
       NullChecksForgetStoresThroughReferenceFields) {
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
  // A reference field may designate any pointer; but an `int` is no pointer.
  EXPECT_THAT(nullObligations(obligationsOf("e1")), ElementsAre("null@6:55"));
  EXPECT_THAT(nullObligations(obligationsOf("e2")), ElementsAre("null@7:47"));
  EXPECT_THAT(nullObligations(obligationsOf("e3")),
              UnorderedElementsAre("null@8:27", "null@8:35", "null@8:57",
                                   "null@8:59=known-non-null"));
  EXPECT_THAT(nullObligations(obligationsOf("ints")),
              ElementsAre("null@9:51=known-non-null"));
}

TEST_F(UnsafetyScoreExtractorTest, NullChecksForgetAtomicAndVolatileAccesses) {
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
int plain(int *ip) { if (g) { *ip = 1; return *g + __builtin_expect(*ip, 1); } return 0; }
)c",
      {"-std=c11", "--target=aarch64-apple-macos"}, "input.c");
  ASSERT_TRUE(AST);
  auto Extractor =
      makeTUSummaryExtractor(UnsafetyScoreEntitySummary::Name.str(), Builder);
  Extractor->HandleTranslationUnit(AST->getASTContext());
  // Another thread may have changed the pointers before an atomic access (the
  // analysis is sound for programs without data races), a device or a
  // handler before a volatile one; a barrier and a builtin called for its
  // effect may matter too. Only the base `s->` of f2 is known.
  for (StringRef F : {"f1", "f4", "load", "v1", "v2", "dmb", "fetch"})
    for (const std::string &O : nullObligations(obligationsOf(F)))
      EXPECT_THAT(O, testing::Not(testing::HasSubstr("known-non-null"))) << F;
  EXPECT_THAT(nullObligations(obligationsOf("f2")),
              UnorderedElementsAre("null@7:28", "null@7:68",
                                   "null@7:70=known-non-null"));
  EXPECT_THAT(nullObligations(obligationsOf("plain")),
              UnorderedElementsAre("null@14:31", "null@14:47=known-non-null",
                                   "null@14:69=known-non-null"));
}

TEST_F(UnsafetyScoreExtractorTest, NullChecksWithoutStrictAliasing) {
  CodeGenOpts.RelaxedAliasing = true;
  compiled();
  extract(R"cpp(
struct S { int *p; };
struct W { void *v; };
int *g;
int t4(S *s) { if (s->p) { *(long *)&s->p = 0; return *s->p; } return 0; }
int t17(int *ip) { if (g) { *ip = 0; return *g; } return 0; }
int t19(S *s, W *w) { if (s->p) { w->v = nullptr; return *s->p; } return 0; }
long l;
int scalar() { if (g) { l = 0; return *g; } return 0; }
)cpp");
  // With -fno-strict-aliasing, a store of any type may change a pointer: only
  // the bases `s->` are known.
  EXPECT_THAT(nullObligations(obligationsOf("t4")),
              UnorderedElementsAre("null@5:21", "null@5:28",
                                   "null@5:39=known-non-null", "null@5:55",
                                   "null@5:57=known-non-null"));
  EXPECT_THAT(nullObligations(obligationsOf("t17")),
              UnorderedElementsAre("null@6:29", "null@6:45"));
  EXPECT_THAT(nullObligations(obligationsOf("t19")),
              UnorderedElementsAre("null@7:28", "null@7:36", "null@7:58",
                                   "null@7:60=known-non-null"));
  EXPECT_THAT(nullObligations(obligationsOf("scalar")),
              ElementsAre("null@9:39"));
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

TEST_F(UnsafetyScoreExtractorTest, AddressOfDereferenceInC) {
  AST = tooling::buildASTFromCodeWithArgs(R"c(
int c(int *p) {
  int *q = &*p;
  int *r = &p[1];
  return *q;
}
)c",
                                          {"-std=c11"}, "input.c");
  ASSERT_TRUE(AST);
  auto Extractor =
      makeTUSummaryExtractor(UnsafetyScoreEntitySummary::Name.str(), Builder);
  Extractor->HandleTranslationUnit(AST->getASTContext());
  // In C, `&*p` is `p` and `&p[1]` is `p + 1`: neither accesses the object,
  // and neither shows that `p` is non-null.
  EXPECT_THAT(obligationsOf("c"),
              UnorderedElementsAre("bounds@4:16=exported:0", "null@5:10",
                                   "lifetime@5:10=exported:0"));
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

TEST_F(UnsafetyScoreExtractorTest, SanitizersOnlyCheckAccesses) {
  compiled();
  extract(R"cpp(
struct S { int m; void f(); };
void g(int &);
int h(int x = *(int *)nullptr);
void accesses(int *p, volatile int *vp, S *s, int i) {
  int arr[4] = {};
  (*p)++;
  g(*p);
  (void)*vp;
  s->f();
  int *e = &arr[i];
  g(arr[i]);
  h();
  void (^b)(void) = ^{ (void)*p; };
}
)cpp",
          {"-std=c++20", "-fblocks", "-fsanitize=null,array-bounds"});
  // None of these is a load or store the sanitizers check.
  for (const std::string &O : obligationsOf("accesses"))
    EXPECT_THAT(O, testing::Not(testing::HasSubstr("sanitizer")));
  EXPECT_THAT(obligationsOf("h"),
              UnorderedElementsAre("null@4:15", "lifetime@4:15"));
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
  // Accessing the annotated field has no undefined behavior of its own.
  // Storing in what a reference parameter designates lets the pointer
  // escape, up to the callers, which provide what it is loaded from.
  EXPECT_THAT(obligationsOf("attrs"),
              UnorderedElementsAre("bounds@11:3", "bounds@12:14",
                                   "escape@13:10=opaque:1"));
}

TEST_F(UnsafetyScoreExtractorTest, SafeBuffersKeysMatchTheBuiltinOperation) {
  extract(R"cpp(
struct Buf { [[clang::unsafe_buffer_usage]] int &operator[](int); };
template <typename T> int &get(T &t, int i) { return t[i]; }
int use(int *p, Buf &b, int i) { return get(p, i) + get(b, i); }
)cpp");
  // The annotated operator and the raw subscript are charged at the `]`. The
  // extent of the buffer `t` refers to is up to the caller.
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
  EXPECT_THAT(Bounds, ElementsAre(ElementsAre("bounds@3:57=exported:0"),
                                  ElementsAre("bounds@3:57")));
}

TEST_F(UnsafetyScoreExtractorTest, RawPointerOperationsChargedOnce) {
  extract(R"cpp(
int raw(int *p, int i) {
  p++;
  return p[i] + *(p + i);
}
)cpp");
  // The Safe Buffers model reports the same three operations.
  EXPECT_THAT(
      obligationsOf("raw"),
      UnorderedElementsAre("bounds@3:4=exported:0", "bounds@4:13=exported:0",
                           "null@4:13", "lifetime@4:13=exported:0",
                           "bounds@4:21=exported:0", "null@4:17",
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

TEST_F(UnsafetyScoreExtractorTest, SafeBuffersInGenericLambdas) {
  extract((LibcDecls + R"cpp(
[[clang::unsafe_buffer_usage]] void legacy(char *);
void generic(char *d, const char *s) {
  auto g = [](char *x, auto y) {
    memcpy(x, y, 1);
    legacy(x);
    [&] { strcpy(x, y); }();
  };
  g(d, s);
}
)cpp")
              .str());
  // The analysis analyzes a lambda in a function only with the function,
  // which has the body of a generic lambda's template rather than of its
  // specializations, so what it may report there is charged anyway.
  using namespace ast_matchers;
  std::vector<std::string> All;
  for (const auto &M : match(cxxMethodDecl(hasName("operator()")).bind("m"),
                             AST->getASTContext()))
    for (std::string &O : obligationsOf(M.getNodeAs<CXXMethodDecl>("m")))
      All.push_back(std::move(O));
  EXPECT_THAT(
      All, UnorderedElementsAre("bounds@12:5", "bounds@13:5", "bounds@14:11"));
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

TEST_F(UnsafetyScoreExtractorTest, SafeBuffersOptOut) {
  WithPreprocessor = true;
  extract(R"cpp(
void *memcpy(void *, const void *, unsigned long);
void optOut(char *d, const char *s, int i) {
#pragma clang unsafe_buffer_usage begin
  memcpy(d, s, 4);
  d[i] = 0;
  d[0] = 0;
#pragma clang unsafe_buffer_usage end
  d[i] = 0;
}
)cpp",
          {"-std=c++20", "-Wunsafe-buffer-usage"});
  // The model does not report `d[0]`, so no suppression hides it. `d[i]`
  // after the region is warned about.
  EXPECT_THAT(
      obligationsOf("optOut"),
      UnorderedElementsAre("bounds@5:3=safe-buffers-opt-out",
                           "bounds@6:6=safe-buffers-opt-out", "null@6:6",
                           "lifetime@6:6=opaque:0", "bounds@7:6=exported:0",
                           "null@7:6=known-non-null", "lifetime@7:6=opaque:0",
                           "bounds@9:6=exported:0", "null@9:6=known-non-null",
                           "lifetime@9:6=opaque:0"));
}

TEST_F(UnsafetyScoreExtractorTest, SafeBuffersOptOutNeedsTheWarning) {
  constexpr StringRef Code = R"cpp(
void *memcpy(void *, const void *, unsigned long);
void optOut(char *d, const char *s, int i) {
#pragma clang unsafe_buffer_usage begin
  memcpy(d, s, 4);
  d[i] = 0;
#pragma clang unsafe_buffer_usage end
}
)cpp";
  WithPreprocessor = true;
  // Only the libc call is warned about, so only its warning is suppressed.
  extract(Code, {"-std=c++20", "-Wunsafe-buffer-usage-in-libc-call"});
  EXPECT_THAT(obligationsOf("optOut"),
              UnorderedElementsAre("bounds@5:3=safe-buffers-opt-out",
                                   "bounds@6:6=exported:0", "null@6:6",
                                   "lifetime@6:6=opaque:0"));
}

TEST_F(UnsafetyScoreExtractorTest, SafeBuffersOptOutCoversArithmetic) {
  WithPreprocessor = true;
  extract(R"cpp(
int *gp();
int optOut(int i) {
  int *p = gp();
#pragma clang unsafe_buffer_usage begin
  return *(p + i) + p[i];
#pragma clang unsafe_buffer_usage end
}
)cpp",
          {"-std=c++20", "-Wunsafe-buffer-usage"});
  // Pointer arithmetic and indexing are both warned about, so both are
  // suppressed.
  std::vector<std::string> Bounds;
  for (const std::string &O : obligationsOf("optOut"))
    if (StringRef(O).starts_with("bounds@"))
      Bounds.push_back(O);
  EXPECT_THAT(Bounds, ElementsAre("bounds@6:14=safe-buffers-opt-out",
                                  "bounds@6:24=safe-buffers-opt-out"));
}

TEST_F(UnsafetyScoreExtractorTest, SafeBuffersOptOutWithoutWarning) {
  WithPreprocessor = true;
  extract(R"cpp(
void *memcpy(void *, const void *, unsigned long);
void optOut(char *d, const char *s) {
#pragma clang unsafe_buffer_usage begin
  memcpy(d, s, 4);
#pragma clang unsafe_buffer_usage end
}
)cpp");
  EXPECT_THAT(obligationsOf("optOut"), ElementsAre("bounds@5:3"));
}

TEST_F(UnsafetyScoreExtractorTest, SafeBuffersOptOutNeedsThePreprocessor) {
  extract(R"cpp(
void *memcpy(void *, const void *, unsigned long);
void optOut(char *d, const char *s) {
#pragma clang unsafe_buffer_usage begin
  memcpy(d, s, 4);
#pragma clang unsafe_buffer_usage end
}
)cpp",
          {"-std=c++20", "-Wunsafe-buffer-usage"});
  EXPECT_THAT(obligationsOf("optOut"), ElementsAre("bounds@5:3"));
}

TEST_F(UnsafetyScoreExtractorTest, SafeBuffersOptOutOfStaticSizedArrays) {
  constexpr StringRef Code = R"cpp(
void array(int i) {
  int a[4] = {};
#pragma clang unsafe_buffer_usage begin
  a[i] = 0;
#pragma clang unsafe_buffer_usage end
}
)cpp";
  WithPreprocessor = true;
  extract(Code, {"-std=c++20", "-Wunsafe-buffer-usage"});
  EXPECT_THAT(obligationsOf("array"),
              ElementsAre("bounds@5:6=safe-buffers-opt-out"));
}

TEST_F(UnsafetyScoreExtractorTest, SafeBuffersIgnoringStaticSizedArrays) {
  constexpr StringRef Code = R"cpp(
void array(int i) {
  int a[4] = {};
#pragma clang unsafe_buffer_usage begin
  a[i] = 0;
#pragma clang unsafe_buffer_usage end
}
)cpp";
  WithPreprocessor = true;
  // Sema does not warn about indexing an array of known size, so no warning
  // is suppressed; the obligation is the same.
  extract(Code, {"-std=c++20", "-Wunsafe-buffer-usage",
                 "-Wno-unsafe-buffer-usage-in-static-sized-array"});
  EXPECT_THAT(obligationsOf("array"), ElementsAre("bounds@5:6"));
}

TEST_F(UnsafetyScoreExtractorTest, SafeBuffersOptOutWhereSemaDoesNotWarn) {
  WithPreprocessor = true;
  extract((LibcDecls + R"cpp(
[[clang::unsafe_buffer_usage]] void annotated(char *d, const char *s) {
#pragma clang unsafe_buffer_usage begin
  memcpy(d, s, 1);
  [&] { strcpy(d, s); }();
#pragma clang unsafe_buffer_usage end
}
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
void ignoredAtStart(char *d, const char *s) {
#pragma clang diagnostic pop
#pragma clang unsafe_buffer_usage begin
  memcpy(d, s, 1);
#pragma clang unsafe_buffer_usage end
}
#pragma clang unsafe_buffer_usage begin
struct WithInit {
  void *p = memcpy(nullptr, nullptr, 0);
};
void *global = memcpy(nullptr, nullptr, 0);
#pragma clang unsafe_buffer_usage end
)cpp")
              .str(),
          {"-std=c++20", "-Wunsafe-buffer-usage"});
  // Sema analyzes neither functions annotated [[clang::unsafe_buffer_usage]]
  // (whose Bounds obligations are exported to the callers), nor those where
  // its warnings are ignored where they start, nor default member
  // initializers and global variables on their own.
  EXPECT_THAT(obligationsOf("annotated"), ElementsAre("bounds@11:3=contract"));
  EXPECT_THAT(obligationsOf("operator()"), ElementsAre("bounds@12:9"));
  EXPECT_THAT(obligationsOf("ignoredAtStart"), ElementsAre("bounds@20:3"));
  EXPECT_THAT(obligationsOf("WithInit"), ElementsAre("bounds@25:13"));
  // What initializes a global outlives the initialization.
  EXPECT_THAT(obligationsOf("global"),
              ElementsAre("escape@27:7", "bounds@27:16"));
}

TEST_F(UnsafetyScoreExtractorTest, SafeBuffersOptOutAfterErrors) {
  WithPreprocessor = true;
  extract(R"cpp(
void *memcpy(void *, const void *, unsigned long);
void optOut(char *d, const char *s) {
#pragma clang unsafe_buffer_usage begin
  memcpy(d, s, 4);
#pragma clang unsafe_buffer_usage end
}
int error = undeclared;
)cpp",
          {"-std=c++20", "-Wunsafe-buffer-usage"});
  // Sema does not run analyses once there are errors.
  EXPECT_THAT(obligationsOf("optOut"), ElementsAre("bounds@5:3"));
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
  // parameters some other way than copying them.
  EXPECT_THAT(library(),
              UnorderedElementsAre("bounds@7:23", "bounds@8:13", "bounds@8:19",
                                   "bounds@8:42", "bounds@8:49=constant-index",
                                   "bounds@8:56", "lifetime@8:56=opaque",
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
                  "lifetime@8:56=opaque", "precondition@8:61=hardening",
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
  // `q` points to the `x` of the previous iteration, which has ended.
  EXPECT_THAT(lifetimes(obligationsOf("previous")),
              ElementsAre("lifetime@22:12"));
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeSafetyNeedsTheWarning) {
  extract(R"cpp(
int local() { int x = 0; int *p = &x; return *p; }
)cpp");
  EXPECT_THAT(lifetimes(obligationsOf("local")), ElementsAre("lifetime@2:46"));
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeSafetyNeedsTheWarningWhereEmitted) {
  extract(R"cpp(
int ignoredAtUse() {
  int x = 0; int *p = &x;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wlifetime-safety"
  return *p;
#pragma clang diagnostic pop
}
int ignoredAtBorrow() {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wlifetime-safety-use-after-scope"
  int x = 0; int *p = &x;
#pragma clang diagnostic pop
  return *p;
}
)cpp",
          LifetimeSafetyArgs);
  EXPECT_THAT(lifetimes(obligationsOf("ignoredAtUse")),
              ElementsAre("lifetime@6:10"));
  EXPECT_THAT(lifetimes(obligationsOf("ignoredAtBorrow")),
              ElementsAre("lifetime@14:10"));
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
  Args.push_back("-lifetime-safety-max-cfg-blocks=2");
  extract(R"cpp(
int local() { int x = 0; int *p = &x; return *p; }
)cpp",
          Args);
  EXPECT_THAT(lifetimes(obligationsOf("local")), ElementsAre("lifetime@2:46"));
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
int partial(bool c) { int x = 0; int *p = c ? &x : call(); return *p; }
int maybeUnset(bool c) { int x = 0; int *p; if (c) p = &x; return *p; }
int null() { int *p = nullptr; return *p; }
int addressTaken() { int x = 0; int *p = &x; int **pp = &p; *pp = &x; return *p; }
int captured() { int x = 0; int *p = &x; auto l = [&] { return *p; }; return *p + l(); }
int laundered() { int x = 0; int *p = (int *)(unsigned long)&x; return *p; }
int S::f() { int *q = &m; return *q; }
)cpp",
          LifetimeSafetyArgs);
  for (StringRef Name : {"param", "fromCall", "fromNew", "loaded", "element",
                         "field", "global", "partial", "maybeUnset", "null",
                         "captured", "laundered", "f", "operator()"})
    for (const std::string &O : lifetimes(obligationsOf(Name)))
      EXPECT_THAT(O, testing::Not(testing::HasSubstr("lifetime-safety")))
          << Name.str();
  // `p` may change through `pp`, which itself points to `p`.
  EXPECT_THAT(lifetimes(obligationsOf("addressTaken")),
              ElementsAre("lifetime@16:61=lifetime-safety", "lifetime@16:78"));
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
  EXPECT_THAT(lifetimes(obligationsOf("scope")), ElementsAre("lifetime@9:53"));
  EXPECT_THAT(lifetimes(obligationsOf("destroyed")),
              ElementsAre("lifetime@10:51"));
  // What an owner owns may be invalidated by operations the analysis does not
  // see.
  EXPECT_THAT(lifetimes(obligationsOf("contents")),
              ElementsAre("lifetime@11:67", "lifetime@11:72"));
  EXPECT_THAT(lifetimes(obligationsOf("jumps")), ElementsAre("lifetime@17:12"));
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
  EXPECT_THAT(lifetimes(obligationsOf("reported")),
              ElementsAre("lifetime@8:10", "lifetime@10:12"));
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
int twoCallees() { int x = 0; S s{}; int *p = pickp(&x); p = s.get(); return *p; }
int spared() { int x = 0; int *q = &x; pickp(&x); return *q; }
)cpp",
          LifetimeSafetyArgs);
  // What a call returns for a `lifetimebound` parameter (or object) borrows
  // only from that argument: proven while it is alive, trusting the callee.
  EXPECT_THAT(lifetimes(obligationsOf("direct")),
              ElementsAre("lifetime@7:34=lifetimebound"));
  EXPECT_THAT(trustsOf("direct"), ElementsAre("lifetime@7:34 pickp@2:6"));
  EXPECT_THAT(lifetimes(obligationsOf("copied")),
              ElementsAre("lifetime@8:54=lifetimebound"));
  EXPECT_THAT(lifetimes(obligationsOf("reference")),
              ElementsAre("lifetime@9:56=lifetimebound"));
  EXPECT_THAT(trustsOf("reference"), ElementsAre("lifetime@9:56 pick@3:6"));
  EXPECT_THAT(trustsOf("object"), ElementsAre("lifetime@10:30 S::get@6:24"));
  // A non-const call may end the object; the result of a call ending what
  // it borrows dangles; nothing propagates through an unannotated call.
  EXPECT_THAT(lifetimes(obligationsOf("invalidated")),
              ElementsAre("lifetime@11:64"));
  EXPECT_THAT(lifetimes(obligationsOf("dangling")),
              ElementsAre("lifetime@12:63"));
  EXPECT_THAT(lifetimes(obligationsOf("unannotated")),
              ElementsAre("lifetime@13:39"));
  // Only the argument for the `lifetimebound` parameter is borrowed.
  EXPECT_THAT(lifetimes(obligationsOf("other")),
              ElementsAre("lifetime@14:40=lifetimebound"));
  EXPECT_THAT(lifetimes(obligationsOf("nested")),
              ElementsAre("lifetime@15:34=lifetimebound"));
  // A proof names one callee.
  EXPECT_THAT(lifetimes(obligationsOf("twoCallees")),
              ElementsAre("lifetime@16:78"));
  // The call is trusted not to end what it is given for such a parameter,
  // but not to keep borrows of it made before valid (it may invalidate what
  // the object owns).
  EXPECT_THAT(lifetimes(obligationsOf("spared")),
              ElementsAre("lifetime@17:58"));
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeBoundCallsInvalidateEarlierResults) {
  extract(R"cpp(
struct [[gsl::Owner(int)]] Vec { int *grow() [[clang::lifetimebound]]; };
int &emplace(Vec &v [[clang::lifetimebound]], int x);
int *grow(Vec &v [[clang::lifetimebound]]);
int oneGrow() { Vec v; int *a = grow(v); return *a; }
int twoGrow() { Vec v; int *a = grow(v); grow(v); return *a; }
int twoEmplace() { Vec v; int *a = &emplace(v, 1); emplace(v, 2); return *a; }
int twoGrowM() { Vec b; int *a = b.grow(); b.grow(); return *a; }
int loop2(int n) {
  Vec v; int s = 0; int *a = grow(v);
  for (int i = 0; i < n; ++i) { int *b = grow(v); s += *a; a = b; }
  return s;
}
int loopOk(int n) {
  Vec v; int *a = grow(v); int s = 0;
  for (int i = 0; i < n; ++i) { s += *a; a = grow(v); }
  return s;
}
)cpp",
          LifetimeSafetyArgs);
  // A call trusted not to end what it borrows from may still invalidate
  // what earlier calls returned (a container growing).
  EXPECT_THAT(lifetimes(obligationsOf("oneGrow")),
              ElementsAre("lifetime@5:49=lifetimebound"));
  EXPECT_THAT(lifetimes(obligationsOf("twoGrow")),
              ElementsAre("lifetime@6:58"));
  EXPECT_THAT(lifetimes(obligationsOf("twoEmplace")),
              ElementsAre("lifetime@7:74"));
  EXPECT_THAT(lifetimes(obligationsOf("twoGrowM")),
              ElementsAre("lifetime@8:61"));
  EXPECT_THAT(lifetimes(obligationsOf("loop2")), ElementsAre("lifetime@11:56"));
  EXPECT_THAT(lifetimes(obligationsOf("loopOk")),
              ElementsAre("lifetime@16:38=lifetimebound"));
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeBoundOfReportedUsesIsNotCredited) {
  extract(R"cpp(
int *deref(int **pp [[clang::lifetimebound]]);
int dangling() { int *x; { int y = 1; x = &y; } int *r = deref(&x); return *r; }
int alive() { int y = 1; int *x = &y; int *r = deref(&x); return *r; }
)cpp",
          LifetimeSafetyArgs);
  // `x` dangles where it is given to `deref`, which the analysis reports:
  // what `deref` returns from it is not proven, whatever it borrows.
  EXPECT_THAT(lifetimes(obligationsOf("dangling")),
              ElementsAre("lifetime@3:76"));
  EXPECT_THAT(lifetimes(obligationsOf("alive")),
              ElementsAre("lifetime@4:66=lifetimebound"));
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

TEST_F(UnsafetyScoreExtractorTest, LifetimeBoundAnnotationsAreChecked) {
  extract(LifetimeBoundDefinitions, {"-std=c++20", "-Wlifetime-safety-all"});
  EXPECT_THAT(annotationsOf("pickp"),
              ElementsAre("lifetimebound:0@2:17=checked"));
  EXPECT_THAT(annotationsOf("get"),
              ElementsAre("lifetimebound:this@5:8=checked"));
  // Returning an unannotated parameter is suggested an annotation; an
  // annotated parameter that is not returned is a violation.
  EXPECT_THAT(annotationsOf("either"),
              ElementsAre("lifetimebound:0@7:18=fired"));
  EXPECT_THAT(annotationsOf("unused"),
              ElementsAre("lifetimebound:0@10:18=fired"));
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeBoundAnnotationsNeedTheWarnings) {
  extract(LifetimeBoundDefinitions, LifetimeSafetyArgs);
  EXPECT_THAT(annotationsOf("pickp"),
              ElementsAre("lifetimebound:0@2:17=disabled"));
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeBoundAnnotationsNeedTheSuggestions) {
  // Nothing checks then that no other parameter is returned.
  extract(LifetimeBoundDefinitions,
          {"-std=c++20", "-Wlifetime-safety",
           "-Wlifetime-safety-lifetimebound-violation"});
  EXPECT_THAT(annotationsOf("pickp"),
              ElementsAre("lifetimebound:0@2:17=disabled"));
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
  // An argument export relying on the callee's annotations, which the
  // whole-program step makes opaque unless it trusts them.
  EXPECT_THAT(lifetimes(obligationsOf("annotated")),
              ElementsAre("lifetime@7:43=exported:0"));
  EXPECT_THAT(trustsOf("annotated"), ElementsAre("lifetime@7:43 as@3:23"));
  EXPECT_THAT(lifetimes(obligationsOf("unannotated")),
              ElementsAre("lifetime@8:47=opaque:0"));
  // What a call returns is not forwarded: what its callee exports is
  // charged at that call.
  EXPECT_THAT(callsOf("forwarded"),
              Contains(testing::StartsWith("direct:use@10:27")));
  EXPECT_THAT(
      callsOf("forwarded"),
      testing::Not(Contains(testing::HasSubstr("use@10:27 0:forwards"))));
}

TEST_F(UnsafetyScoreExtractorTest, FieldsOfAggregateParametersAreTheirs) {
  extract(R"cpp(
struct Box { int *p; int n; };
struct Pair { Box a; int *q; };
struct NotAggregate { NotAggregate(int *); int *p; };
int unbox(Box b) { return *b.p; }
int nested(Pair p) { return *p.a.p + *p.q; }
int changed(Box b) { int x = 0; b.p = &x; return *b.p; }
int classy(NotAggregate o) { return *o.p; }
int g;
void escapes(Box *);
void top() {
  int w = 1, v = 2, u = 3, t = 4, r = 5;
  unbox(Box{&w});
  Box b{&v};
  unbox(b);
  unbox(Box{&g});
  unbox(Box{nullptr});
  Box c{&u};
  escapes(&c);
  unbox(c);
  Box d{&u, 1};
  d.n = 2;
  unbox(d);
  nested(Pair{{&t}, &r});
  Box e{nullptr};
  unbox(e);
}
)cpp",
          LifetimeSafetyArgs);
  // A pointer field of a by-value aggregate parameter it does not change is
  // the parameter's.
  EXPECT_THAT(lifetimes(obligationsOf("unbox")),
              ElementsAre("lifetime@5:27=exported:0"));
  EXPECT_THAT(
      lifetimes(obligationsOf("nested")),
      ElementsAre("lifetime@6:29=exported:0", "lifetime@6:38=exported:0"));
  EXPECT_THAT(lifetimes(obligationsOf("changed")),
              ElementsAre("lifetime@7:50=opaque:0"));
  EXPECT_THAT(lifetimes(obligationsOf("classy")),
              ElementsAre("lifetime@8:37=opaque:0"));
  // A braced list, or a local variable initialized by one and only copied,
  // whose pointers are proven (or null, or static storage) decides them;
  // not a variable whose address is taken, or that is changed. (A call
  // given a pointer to a local by value may end it, so each local is
  // borrowed once.)
  EXPECT_THAT(callsOf("top"),
              ElementsAre("direct:unbox@13:3 0:live",
                          "direct:unbox@15:3 0:live",
                          "direct:unbox@16:3 0:live:static",
                          "direct:unbox@17:3 0:live:static",
                          "direct:escapes@19:3 0:live,own", "direct:unbox@20:3",
                          "direct:unbox@23:3", "direct:nested@24:3 0:live",
                          "direct:unbox@26:3 0:live:static"));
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
  // proven, trusting what clang infers of the view); the call is no access
  // of its own.
  EXPECT_THAT(lifetimes(obligationsOf("viaData")),
              ElementsAre("lifetime@36:61=lifetimebound"));
  // A span parameter (or a copy of it, or a span of a pointer parameter) is
  // the parameter's: exported to the calls. A const member function of the
  // span neither changes it nor ends what it views; an assignment changes
  // it.
  EXPECT_THAT(lifetimes(obligationsOf("param")),
              ElementsAre("lifetime@37:41=exported:0"));
  EXPECT_THAT(lifetimes(obligationsOf("copied")),
              ElementsAre("lifetime@38:64=exported:0"));
  EXPECT_THAT(lifetimes(obligationsOf("changed")),
              ElementsAre("lifetime@39:68=opaque"));
  EXPECT_THAT(lifetimes(obligationsOf("pointed")),
              ElementsAre("lifetime@41:57=exported:0"));
  // An iterator is a view; what `begin()` returns borrows from the
  // container, trusting its annotation.
  EXPECT_THAT(lifetimes(obligationsOf("iterated")),
              ElementsAre("lifetime@40:44=exported:0"));
  EXPECT_THAT(trustsOf("iterated"),
              ElementsAre("lifetime@40:44 std::vector::begin@9:12"));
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
  // A view of a live local array is proven, one of static storage decides
  // it too; a parameter forwards it. (A call given a span by value may end
  // what it views, so the last call is not proven.)
  EXPECT_THAT(callsOf("forward"),
              ElementsAre("direct:param@34:40 0:forwards=0"));
  EXPECT_THAT(callsOf("callers"),
              ElementsAre("direct:param@38:10 0:live",
                          "direct:param@38:21 0:live:static",
                          "direct:param@38:32 0:forwards=0",
                          "direct:forward@38:62"));
}

TEST_F(UnsafetyScoreExtractorTest, RangeForOverViewsHasLifetime) {
  extract((ViewLibrary + R"cpp(
int ranged() { int a[4] = {}; std::span<int> s = a; int r = 0; for (int x : s) r += x; return r + s[0]; }
int param(std::span<int> s) { int r = 0; for (int x : s) r += x; return r; }
void grow(int *);
int ended() { int a[4] = {}; std::span<int> s = a; int r = 0; for (int &x : s) grow(&x); return r; }
int array() { int a[4] = {}; int r = 0; for (int x : a) r += x; return r; }
)cpp")
              .str(),
          LifetimeSafetyArgs);
  // A range-based for over a view is one access through it, decided as
  // one: proven if what the view borrows where the loop reads it is alive
  // at every iteration (the iteration ends nothing, so the access after the
  // loop is proven too), exported for a view parameter. A call given an
  // element in the loop may end the array. Iterating over an array is free.
  EXPECT_THAT(lifetimes(obligationsOf("ranged")),
              ElementsAre("lifetime@33:75=lifetime-safety",
                          "lifetime@33:102=lifetime-safety"));
  EXPECT_THAT(lifetimes(obligationsOf("param")),
              ElementsAre("lifetime@34:53=exported:0"));
  EXPECT_THAT(lifetimes(obligationsOf("ended")), Contains("lifetime@36:75"));
  EXPECT_THAT(lifetimes(obligationsOf("array")), ElementsAre());
}

TEST_F(UnsafetyScoreExtractorTest, AggregateViewsAreDecidedByTheirFields) {
  extract(R"cpp(
struct [[gsl::Pointer(int)]] V2 { int *p, *q; };
int f(V2 v) { return *v.q; }
extern int *P;
int both() { int a[1] = {}, b[1] = {}; return f(V2{a, b}); }
int first() { int a[1] = {}; return f(V2{a, P}); }
int second() { int a[1] = {}; return f(V2{P, a}); }
)cpp",
          LifetimeSafetyArgs);
  // A view that is an aggregate is decided as one when it is not as a view:
  // every pointer its fields are initialized with is proven.
  EXPECT_THAT(callsOf("both"), ElementsAre("direct:f@5:47 0:live"));
  EXPECT_THAT(callsOf("first"), ElementsAre("direct:f@6:37"));
  EXPECT_THAT(callsOf("second"), ElementsAre("direct:f@7:38"));
}

TEST_F(UnsafetyScoreExtractorTest, PointersBoundToReferencesMustBeUnaliased) {
  extract(R"cpp(
int deref(int *const &p) { return *p; }
int plain() { int x = 0; int *p = &x; return deref(p); }
int aliased() {
  int x = 0;
  int *p = &x;
  int *&r = p;
  {
    int y = 0;
    r = &y;
  }
  return deref(p);
}
)cpp",
          LifetimeSafetyArgs);
  // The pointer a reference argument designates is proven only if nothing
  // the analysis does not follow may have changed it: here `r` makes it
  // point to `y`, whose scope has ended.
  EXPECT_THAT(callsOf("plain"), ElementsAre("direct:deref@3:46 0:live"));
  EXPECT_THAT(callsOf("aliased"), ElementsAre("direct:deref@12:10"));
}

TEST_F(UnsafetyScoreExtractorTest, ViewAccessorsExportForTheObject) {
  extract(R"cpp(
struct [[gsl::Pointer(int)]] View {
  int *p;
  int &operator[](unsigned i) const { return p[i]; }
  int &get() { return *p; }
};
int user(View v) { return v[0]; }
)cpp",
          LifetimeSafetyArgs);
  // A const member function of a view of the scored code dereferencing its
  // pointer field accesses what the view views where it is called: exported
  // for the object, and forwarded by a view parameter. A non-const one may
  // change the view first: charged in its body.
  EXPECT_THAT(lifetimes(obligationsOf("operator[]")),
              ElementsAre("lifetime@4:49=exported:this"));
  EXPECT_THAT(lifetimes(obligationsOf("get")), ElementsAre("lifetime@5:23"));
  EXPECT_THAT(callsOf("user"),
              ElementsAre("operator:View::operator[]@7:30 this:forwards=0"));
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
  // A closure holding the address of `x` or `z` may end it whenever it is
  // called, so neither `*p` nor `*r` is proven.
  EXPECT_THAT(lifetimes(obligationsOf("outer")),
              ElementsAre("lifetime@9:16", "lifetime@9:21"));
  EXPECT_THAT(
      lifetimes(obligationsOf("operator()")),
      ElementsAre("lifetime@5:49=lifetime-safety", "lifetime@5:54=opaque"));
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

TEST_F(UnsafetyScoreExtractorTest, LifetimeSafetyCallsMayEndObjects) {
  extract(R"cpp(
struct T { ~T(); int m; void destroySelf(); int get() const; };
struct S { T t; int m; };
template <class U> void destroyAt(U *u) { u->~U(); }
void end(T &t) { t.~T(); }
void endInt(int &i);
void observe(const T &t);
int pointer() { T t; T *p = &t; destroyAt(&t); return p->m; }
int reference() { T t; T *p = &t; end(t); return p->m; }
int member() { T t; T *p = &t; t.destroySelf(); return p->m; }
int subobject() { S s; T *p = &s.t; end(s.t); return p->m; }
int enclosing() { S s; S *p = &s; endInt(s.m); return p->m; }
int alias() { T t; T *p = &t; T *q = p; destroyAt(q); return p->m; }
int borrowedAfter() { T t; end(t); T *p = &t; return p->m; }
int observed() { T t; T *p = &t; observe(t); return p->m + t.get(); }
)cpp",
          LifetimeSafetyArgs);
  for (const char *Name : {"pointer", "reference", "member", "subobject",
                           "enclosing", "alias", "borrowedAfter"})
    EXPECT_NOT_PROVEN(Name);
  // A const reference or a const member function cannot end the object.
  EXPECT_THAT(lifetimes(obligationsOf("observed")),
              ElementsAre("lifetime@15:54=lifetime-safety"));
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeSafetyStorageReuse) {
  extract(R"cpp(
void *operator new(unsigned long, void *p) noexcept;
template <class T> T *constructAt(T *p) { return new (p) T(); }
union U { int a; float b; };
struct WithUnion { U u; int m; };
using I = int;
int placement() { int x = 0; int *p = &x; new (&x) float(1); return *p; }
int construct() { int x = 0; int *p = &x; constructAt(&x); return *p; }
int unionMember() { U u; u.a = 1; int *p = &u.a; u.b = 1; return *p; }
int inUnion() { WithUnion w{}; int *p = &w.m; return *p; }
int pseudoDestructor() { int x = 0; int *p = &x; x.~I(); return *p; }
)cpp",
          LifetimeSafetyArgs);
  for (const char *Name :
       {"placement", "construct", "unionMember", "inUnion", "pseudoDestructor"})
    EXPECT_NOT_PROVEN(Name);
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeSafetyVariableLengthArrays) {
  extract(R"cpp(
int reset(int **pp) { *pp = nullptr; return 1; }
int vla() {
  int x = 0;
  int *p = &x;
  (void)sizeof(char[reset(&p)]);
  return *p;
}
int notVla() {
  int x = 0;
  int *p = &x;
  (void)sizeof(p);
  return *p;
}
)cpp",
          {"-std=gnu++20", "-Wno-vla-cxx-extension", "-Wlifetime-safety"});
  // The size of a variable-length array is computed, so `p` is aliased.
  EXPECT_NOT_PROVEN("vla");
  EXPECT_THAT(lifetimes(obligationsOf("notVla")),
              ElementsAre("lifetime@13:10=lifetime-safety"));
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeSafetyPointerArithmetic) {
  extract(R"cpp(
int plus() { int x = 0; int *p = &x; p = p + 1; return *p; }
int minus() { int x = 0; int *p = &x; p = p - 1; return *p; }
int increment() { int x = 0; int *p = &x; p++; return *p; }
int decrement() { int x = 0; int *p = &x; --p; return *p; }
int compound() { int x = 0; int *p = &x; p += 1; return *p; }
int copy() { int x = 0; int *p = &x; int *q = p + 1; return *q; }
int array() { int a[3] = {}; int *p = a; ++p; p += 1; int *q = p - 1; return *p + *q; }
)cpp",
          LifetimeSafetyArgs);
  for (const char *Name :
       {"plus", "minus", "increment", "decrement", "compound", "copy"})
    EXPECT_NOT_PROVEN(Name);
  // Within an array, a pointer stays in the same storage; leaving it is a
  // Bounds violation.
  EXPECT_THAT(lifetimes(obligationsOf("array")),
              ElementsAre("lifetime@8:78=lifetime-safety",
                          "lifetime@8:83=lifetime-safety"));
}

TEST_F(UnsafetyScoreExtractorTest, LifetimeSafetyEscapes) {
  extract(R"cpp(
int *global;
void later();
int toGlobal() { int x = 0; int *p = &x; global = &x; later(); return *p; }
int byReference() {
  int x = 0;
  int *p = &x;
  auto l = [&x] {};
  l();
  return *p;
}
)cpp",
          LifetimeSafetyArgs);
  // `later` may end `x` through `global`, and `l` through its capture.
  EXPECT_NOT_PROVEN("toGlobal");
  EXPECT_NOT_PROVEN("byReference");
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

TEST_F(UnsafetyScoreExtractorTest, WebKitSmartPointerLocals) {
  extract(std::string(WebKitMocks) + R"cpp(
int field() {
  RefPtr<Node> p = getNode();
  sideEffect();
  return p.get()->x;
}
void call() {
  RefPtr<Node> p = getNode();
  p.get()->update();
}
void resetByArgument() {
  RefPtr<Node> p = getNode();
  p.get()->take(clear(p));
}
void resetThroughDereference() {
  RefPtr<Node> p = getNode();
  (*p.get()).take(clear(p));
}
void nonTrivialArgument() {
  RefPtr<Node> p = getNode();
  p.get()->take(sideEffectInt());
}
int nonTrivialOperand() {
  RefPtr<Node> p = getNode();
  return p.get()->x + sideEffectInt();
}
void parameter(RefPtr<Node> p) { p.get()->update(); }
)cpp");
  // Nothing but trivial code runs between `p.get()` and the dereference, and
  // the callee cannot reach `p`.
  EXPECT_THAT(withoutLocations(obligationsOf("field")),
              ElementsAre("null", "lifetime?if:webkit-ref-counted"));
  EXPECT_THAT(withoutLocations(obligationsOf("call")),
              ElementsAre("null", "lifetime?if:webkit-ref-counted"));
  // Non-trivial code may reset `p` after the raw pointer is taken, though
  // the checkers accept it.
  for (const char *Name :
       {"resetByArgument", "resetThroughDereference", "nonTrivialArgument"})
    EXPECT_THAT(withoutLocations(obligationsOf(Name)),
                ElementsAre("null", "lifetime"))
        << Name;
  EXPECT_THAT(withoutLocations(obligationsOf("nonTrivialOperand")),
              ElementsAre("overflow", "null", "lifetime"));
  // Parameters are protected by the callers: what `p` holds is up to them,
  // though what they know about it does not decide it.
  EXPECT_THAT(withoutLocations(obligationsOf("parameter")),
              ElementsAre("null", "lifetime=opaque:0"));
}

TEST_F(UnsafetyScoreExtractorTest, WebKitSmartPointerMembersAndGlobals) {
  extract(std::string(WebKitMocks) + R"cpp(
RefPtr<Node> global = getNode();
extern const RefPtr<Node> constGlobal;
struct Holder {
  RefPtr<Node> m;
  void call() { m.get()->update(); }
  int field() { return m.get()->x; }
  int fieldThenCall() { return m.get()->x + sideEffectInt(); }
};
void globalCall() { global.get()->update(); }
int globalField() { return global.get()->x; }
void constGlobalCall() { constGlobal.get()->update(); }
)cpp");
  // The callee may reset a member or a global: the CallArgs checker
  // reports `m->update()` but not `m.get()->update()`.
  EXPECT_THAT(withoutLocations(obligationsOf("call")),
              ElementsAre("null", "lifetime"));
  EXPECT_THAT(withoutLocations(obligationsOf("globalCall")),
              ElementsAre("null", "lifetime"));
  EXPECT_THAT(withoutLocations(obligationsOf("fieldThenCall")),
              ElementsAre("overflow", "null", "lifetime"));
  // Nothing may reset them in a trivial full-expression.
  EXPECT_THAT(withoutLocations(obligationsOf("field")),
              ElementsAre("null", "lifetime?if:webkit-ref-counted"));
  EXPECT_THAT(withoutLocations(obligationsOf("globalField")),
              ElementsAre("null", "lifetime?if:webkit-ref-counted"));
  // A const global smart pointer is never reset.
  EXPECT_THAT(withoutLocations(obligationsOf("constGlobalCall")),
              ElementsAre("null", "lifetime?if:webkit-ref-counted"));
}

TEST_F(UnsafetyScoreExtractorTest, WebKitRawLocals) {
  extract(std::string(WebKitMocks) + R"cpp(
int guarded() {
  RefPtr<Node> protector = getNode();
  {
    Node *n = protector.get();
    sideEffect();
    n->update();
    return n->x;
  }
}
int reassigned() {
  RefPtr<Node> first = getNode();
  RefPtr<Node> second = getNode();
  {
    Node *n = first.get();
    sideEffect();
    n = second.get();
    return n->x;
  }
}
int unprotected() {
  Node *n = getNode();
  sideEffect();
  return n->x;
}
int unprotectedStore() {
  RefPtr<Node> protector = getNode();
  {
    Node *n = protector.get();
    n = getNode();
    sideEffect();
    return n->x;
  }
}
int sameScope() {
  RefPtr<Node> protector = getNode();
  Node *n = protector.get();
  sideEffect();
  return n->x;
}
int byParameter(RefPtr<Node> &owner) {
  {
    Node *n = owner.get();
    sideEffect();
    return n->x;
  }
}
int aliasedGuardian() {
  RefPtr<Node> protector = getNode();
  RefPtr<Node> &alias = protector;
  {
    Node *n = protector.get();
    clear(alias);
    return n->x;
  }
}
int addressTaken(Node **out) {
  RefPtr<Node> protector = getNode();
  {
    Node *n = protector.get();
    out = &n;
    sideEffect();
    return n->x;
  }
}
int rawParameter(Node *n) {
  sideEffect();
  return n->x;
}
)cpp");
  // A local smart pointer in an enclosing scope guards `n`.
  EXPECT_THAT(withoutLocations(obligationsOf("guarded")),
              ElementsAre("null", "lifetime?if:webkit-ref-counted",
                          "null=known-non-null",
                          "lifetime?if:webkit-ref-counted"));
  EXPECT_THAT(withoutLocations(obligationsOf("reassigned")),
              ElementsAre("null", "lifetime?if:webkit-ref-counted"));
  // The LocalVars checker would report `n`, but whether it does or not, the
  // object may be freed: nothing decides these.
  for (const char *Name :
       {"unprotected", "unprotectedStore", "sameScope", "aliasedGuardian"})
    EXPECT_THAT(withoutLocations(obligationsOf(Name)),
                ElementsAre("null", "lifetime"))
        << Name;
  // What depends on a parameter is charged at the calls.
  for (const char *Name : {"byParameter", "addressTaken"})
    EXPECT_THAT(withoutLocations(obligationsOf(Name)),
                ElementsAre("null", "lifetime=opaque:0"))
        << Name;
  // The callers decide about a parameter.
  EXPECT_THAT(withoutLocations(obligationsOf("rawParameter")),
              ElementsAre("null", "lifetime=exported:0"));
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
  // It does not report a field access, a trivial member function, or a
  // parameter, which the callers protect: they are charged instead.
  EXPECT_THAT(withoutLocations(obligationsOf("field")),
              ElementsAre("null", "lifetime"));
  EXPECT_THAT(withoutLocations(obligationsOf("trivialCall")),
              ElementsAre("null", "lifetime"));
  // `update` may end the object, so what the callers know about its
  // lifetime does not decide it.
  EXPECT_THAT(withoutLocations(obligationsOf("parameterCall")),
              ElementsAre("null", "lifetime=opaque:0"));
}

TEST_F(UnsafetyScoreExtractorTest, WebKitSuppressions) {
  extract(std::string(WebKitMocks) + R"cpp(
void suppressedCall() {
  [[clang::suppress]] getNode()->update();
}
int suppressedLocal() {
  RefPtr<Node> protector = getNode();
  {
    [[clang::suppress]] Node *n = protector.get();
    sideEffect();
    return n->x;
  }
}
[[clang::suppress]] void suppressedFunction() { getNode()->update(); }
void otherRule() {
  [[clang::suppress("type")]] getNode()->update();
}
)cpp");
  EXPECT_THAT(withoutLocations(obligationsOf("suppressedCall")),
              ElementsAre("null", "lifetime?suppressed-if:webkit-ref-counted"));
  EXPECT_THAT(withoutLocations(obligationsOf("suppressedLocal")),
              ElementsAre("null", "lifetime?suppressed-if:webkit-ref-counted"));
  EXPECT_THAT(withoutLocations(obligationsOf("suppressedFunction")),
              ElementsAre("null", "lifetime?suppressed-if:webkit-ref-counted"));
  // The analyzer ignores a suppression naming rules.
  EXPECT_THAT(withoutLocations(obligationsOf("otherRule")),
              ElementsAre("null", "lifetime?if:webkit-ref-counted"));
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
  Obligation O{ObligationCategory::Lifetime, 0, 1, 1};
  auto None = [](Mechanism) { return false; };
  auto All = [](Mechanism) { return true; };
  auto Checked = [](Mechanism M) { return M == Mechanism::WebKitChecked; };
  EXPECT_EQ(O.getVerdict(All), Verdict::Unsafe);
  O.addConditional(Mechanism::WebKitChecked, /*Suppressed=*/false);
  EXPECT_EQ(O.getVerdict(Checked), Verdict::Trapped);
  O.addConditional(Mechanism::WebKitRefCounted, /*Suppressed=*/true);
  EXPECT_THAT(O.Conditional,
              ElementsAre(ConditionalVerdict{Mechanism::WebKitRefCounted, true},
                          ConditionalVerdict{Mechanism::WebKitChecked, false}));
  EXPECT_EQ(O.getVerdict(), Verdict::Unsafe);
  EXPECT_EQ(O.getVerdict(None), Verdict::Unsafe);
  EXPECT_EQ(O.getVerdict(All), Verdict::Trapped);
  EXPECT_EQ(O.getVerdict(
                [](Mechanism M) { return M == Mechanism::WebKitRefCounted; }),
            Verdict::Suppressed);
  // An unconditional mechanism decides whatever is in force.
  O.By = Mechanism::SafeBuffersOptOut;
  EXPECT_EQ(O.getVerdict(All), Verdict::Suppressed);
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
)cpp");
  // Outlining `*p` into a helper does not hide it: the helper exports the
  // lifetime of what it dereferences to its callers, which decide it for
  // what they pass, or forward it. Whether `p` is null the helper can check
  // itself: that is charged once, in its body.
  EXPECT_THAT(obligationsOf("deref"),
              ElementsAre("null@2:29", "lifetime@2:29=exported:0"));
  EXPECT_THAT(obligationsOf("use"),
              UnorderedElementsAre("overflow@6:22", "overflow@6:33"));
  EXPECT_THAT(callsOf("use"),
              ElementsAre("direct:deref@6:12", "direct:deref@6:24 0:forwards=0",
                          "direct:deref@6:35 0:forwards=1",
                          "direct:deref@7:10 0:live:static,static"));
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
  EXPECT_THAT(obligationsOf("local"), ElementsAre("cast@8:26"));
  EXPECT_THAT(obligationsOf("operator()"), ElementsAre("cast@9:46=opaque"));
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
  // Assigning a member makes it active (through `.` and array indexing);
  // reading one, binding a reference to it or taking its address may read
  // an inactive member. A member of an anonymous union is a union member.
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
  // up to the code naming the object.
  EXPECT_THAT(obligationsOf("get"), ElementsAre("union@22:45=exported:this"));
}

TEST_F(UnsafetyScoreExtractorTest, UnionMembersBecomeActive) {
  extract(R"cpp(
void *operator new(unsigned long, void *p) noexcept;
namespace std {
template <class T, class... A> T *construct_at(T *p, A &&...);
}
struct Str { Str(); ~Str(); Str &operator=(const Str &); };
struct T { int a; };
union W { int i; Str s; T t; W() {} ~W() {} };
void activate(W &w, T t) {
  new (&w.s) Str();
  std::construct_at(&w.t);
  w.t = t;
  w.s = Str();
}
)cpp");
  // Constructing an object in a member, or assigning one trivially, makes
  // it active; a non-trivial assignment reads the member it assigns.
  EXPECT_THAT(obligationsOf("activate"), ElementsAre("union@13:5=exported:0"));
}

TEST_F(UnsafetyScoreExtractorTest, PointerToMemberOfUnion) {
  extract(R"cpp(
union U { int i; float f; };
int read(U &u, int U::*m) { return u.*m; }
int readThrough(U *u, int U::*m) { return u->*m; }
void write(U &u, int U::*m) { u.*m = 1; }
)cpp");
  // Which member a member pointer names is not known: reading through it
  // may read an inactive member, assigning through it makes it active.
  EXPECT_THAT(obligationsOf("read"),
              ElementsAre("null@3:37", "union@3:37=exported:0"));
  EXPECT_THAT(obligationsOf("readThrough"),
              UnorderedElementsAre("null@4:44", "lifetime@4:44=exported:0",
                                   "null@4:44#1", "union@4:44=exported:0"));
  EXPECT_THAT(obligationsOf("write"), ElementsAre("null@5:32"));
}

TEST_F(UnsafetyScoreExtractorTest, ObligationsAboutThisAreExported) {
  extract(R"cpp(
struct V {
  int tag;
  union { int i; float f; };
  float asF() const { return f; }
  float twice() const { return asF() + this->asF(); }
  V() : tag(0) { (void)f; }
  ~V() { (void)f; (void)asF(); }
  void lambda() { [this] { (void)f; }(); }
};
struct W : V {
  W() : V() {}
};
struct Base { int get(); };
struct Impl : Base { int x; };
int Base::get() { return static_cast<Impl *>(this)->x; }
float call(V &v, V *p) { V local; return v.asF() + p->asF() + local.asF(); }
int down(Impl &i) { return i.get(); }
)cpp");
  // Which member of a union the object a method is called on has active,
  // or what type it really has, is up to the code naming the object.
  EXPECT_THAT(obligationsOf("asF"), ElementsAre("union@5:30=exported:this"));
  EXPECT_THAT(callsOf("twice"),
              ElementsAre("direct:V::asF@6:32 this:forwards=this",
                          "direct:V::asF@6:46 this:forwards=this"));
  EXPECT_THAT(obligationsOf("V::V"), ElementsAre("union@7:24=exported:this"));
  EXPECT_THAT(callsOf("W::W"),
              ElementsAre("constructor:V::V@12:9 this:forwards=this"));
  // A destructor is called where no call shows it: what it reads is charged
  // in its body, and its calls do not forward its object.
  EXPECT_THAT(obligationsOf("~V"), ElementsAre("union@8:16"));
  EXPECT_THAT(callsOf("~V"), ElementsAre("direct:V::asF@8:25"));
  // In a lambda, `this` is a capture.
  EXPECT_THAT(obligationsOf("operator()"), ElementsAre("union@9:34=opaque"));
  // The lifetime of `this` is charged where the call names the object.
  EXPECT_THAT(obligationsOf("get"), ElementsAre("null@16:51", "lifetime@16:51",
                                                "cast@16:26=exported:this"));
  EXPECT_THAT(callsOf("call"),
              ElementsAre("constructor:V::V@17:28 this:own",
                          "direct:V::asF@17:44 this:forwards=0",
                          "direct:V::asF@17:55 this:forwards=1",
                          "direct:V::asF@17:69"));
  EXPECT_THAT(callsOf("down"),
              ElementsAre("direct:Base::get@18:30 this:forwards=0"));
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
  // The calls a range-based for makes, and those of a defaulted assignment,
  // are not recorded: what they call may be called where no call shows it.
  EXPECT_THAT(addressTakenOf("sum"),
              UnorderedElementsAre("C::begin", "C::end"));
  EXPECT_THAT(addressTakenOf("assign"), ElementsAre("M::operator="));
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
)cpp");
  // What the function decides itself is not exported.
  EXPECT_THAT(
      obligationsOf("checked"),
      ElementsAre("null@4:34=known-non-null", "lifetime@4:34=exported:0"));
  // A parameter that may change to another value is still provided by the
  // caller, but what the caller knows about it does not decide it.
  EXPECT_THAT(obligationsOf("assigned"),
              ElementsAre("null@5:44", "lifetime@5:44=opaque:0"));
  // Arithmetic stays in the caller's buffer, or violates its bounds.
  EXPECT_THAT(obligationsOf("incremented"),
              ElementsAre("bounds@6:27=exported:0", "null@6:39",
                          "lifetime@6:39=exported:0"));
  EXPECT_THAT(obligationsOf("escaped"),
              ElementsAre("null@7:40", "lifetime@7:40=opaque:0"));
  // A capture is provided by whoever calls the lambda.
  EXPECT_THAT(obligationsOf("operator()"),
              ElementsAre("null@8:44", "lifetime@8:44=opaque"));
  // Copies are followed; an aggregate holding the pointer is not.
  EXPECT_THAT(obligationsOf("local"),
              ElementsAre("null@9:40", "lifetime@9:40=exported:0"));
  EXPECT_THAT(obligationsOf("member"),
              ElementsAre("null@10:56", "lifetime@10:56=opaque:0"));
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
  // is about two of them, and is charged in the body.
  std::vector<std::string> Bounds;
  for (const std::string &O : obligationsOf("bounds"))
    if (StringRef(O).starts_with("bounds"))
      Bounds.push_back(O);
  EXPECT_THAT(Bounds,
              ElementsAre("bounds@3:14=exported:0", "bounds@4:14=exported:0",
                          "bounds@5:14=exported:0", "bounds@6:13=exported:0",
                          "bounds@6:20", "bounds@6:30"));
}

TEST_F(UnsafetyScoreExtractorTest, UnsafeBufferUsageExportsBounds) {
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
  // The attribute makes the callers responsible for the bounds: each call is
  // charged one Bounds obligation, which stands for those of the body.
  EXPECT_THAT(obligationsOf("get"),
              UnorderedElementsAre("bounds@4:13=contract", "null@4:13",
                                   "lifetime@4:13=exported:0",
                                   "bounds@4:25=contract", "null@4:25",
                                   "lifetime@4:25", "overflow@4:15"));
  EXPECT_THAT(obligationsOf("use"), ElementsAre("bounds@6:26"));
  EXPECT_THAT(callsOf("use"),
              ElementsAre("direct:get@6:26 contract:bounds@6:26 0:forwards=0"));
  EXPECT_THAT(callsOf("make"),
              ElementsAre("constructor:C::C@10:23 contract:bounds@10:23 "
                          "0:forwards=0 this:own"));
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
  // Variadic arguments have no obligations. `p + 1` forwards `p`, as it is
  // offset within the same buffer; `&r` and `r` forward the object `r`
  // designates, and `this`, `m` and `&m` the object `self` is called on.
  // `make` exports nothing, so its call is not recorded.
  EXPECT_THAT(callsOf("self"), ElementsAre("direct:g@9:18 0:forwards=this "
                                           "1:forwards=this 2:forwards=this"));
  EXPECT_THAT(callsOf("args"),
              ElementsAre("direct:f@12:3", "direct:f@13:3 0:forwards=1",
                          "direct:f@14:3", "direct:f@15:3",
                          "direct:f@16:3 0:forwards=0",
                          "direct:g@17:3 0:live:static,static 1:forwards=1 "
                          "2:forwards=0"));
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
  // `two` may end `x` through either parameter before it uses the other.
  EXPECT_THAT(callsOf("both"), ElementsAre("direct:two@6:26"));
  // Known gap: the call's own endings are only set aside within a block,
  // not in the branches of a conditional computing the argument.
  EXPECT_THAT(callsOf("either"), ElementsAre("direct:f@7:41"));
  // But once it ran, the object may have ended.
  EXPECT_THAT(callsOf("again"),
              ElementsAre("direct:f@8:27 0:live", "direct:f@8:34"));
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
  // The callee dereferences what it was promised (provided no other
  // translation unit sees `deref` without it); each call converts its
  // argument, and a second conversion of the same variable cannot be the
  // first to find it null.
  EXPECT_THAT(obligationsOf("deref"), ElementsAre("null@2:37=declared-non-null",
                                                  "lifetime@2:37=exported:0"));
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
                  "null@12:30=declared-non-null", "lifetime@12:30=opaque:0",
                  "null@12:32=known-non-null", "lifetime@12:32=exported:0",
                  "overflow@12:36", "null@12:38=declared-non-null",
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
  EXPECT_THAT(
      obligationsOf("viaTypedef"),
      ElementsAre("null@3:39=declared-non-null", "lifetime@3:39=exported:0"));
  EXPECT_THAT(obligationsOf("calls"),
              UnorderedElementsAre("null@7:47", "null@7:60", "overflow@7:50"));
}

TEST_F(UnsafetyScoreExtractorTest, NonNullAttributes) {
  extract(R"cpp(
__attribute__((nonnull)) int all(int *p) { return *p; }
int one(int *p __attribute__((nonnull))) { return *p; }
int reset(int *p __attribute__((nonnull)), int *q) { p = q; return *p; }
__attribute__((returns_nonnull)) int *make(int *p) { return p; }
int use(int *a, int *b, int *c) { return all(a) + one(b) + *make(c); }
)cpp");
  // The attribute does not make the parameter's type non-null, so a body
  // that assigns it is not trusted.
  EXPECT_THAT(obligationsOf("all"), ElementsAre("null@2:51=declared-non-null",
                                                "lifetime@2:51=exported:0"));
  EXPECT_THAT(obligationsOf("one"), ElementsAre("null@3:51=declared-non-null",
                                                "lifetime@3:51=exported:0"));
  EXPECT_THAT(obligationsOf("reset"),
              UnorderedElementsAre("null@4:68", "lifetime@4:68=opaque"));
  EXPECT_THAT(obligationsOf("make"), ElementsAre("null@5:61"));
  EXPECT_THAT(obligationsOf("use"),
              UnorderedElementsAre(
                  "null@6:46", "null@6:55", "overflow@6:49", "overflow@6:58",
                  "null@6:60=declared-non-null", "lifetime@6:60=opaque:2"));
}

TEST_F(UnsafetyScoreExtractorTest, NonNullThatIsNotTrusted) {
  extract(R"cpp(
struct B { virtual int f(int *p); };
struct D : B { int f(int *_Nonnull p) override { return *p; } };
int redeclared(int *p);
int redeclared(int *_Nonnull p) { return *p; }
int main(int argc, char *_Nonnull *_Nonnull argv) { return **argv; }
)cpp");
  // Calls through B, calls that see the first declaration and the runtime do
  // not convert to non-null. What `main` reads through its parameters is
  // trusted, the runtime calling it being charged as an escape.
  EXPECT_THAT(obligationsOf("D::f"),
              UnorderedElementsAre("null@3:57", "lifetime@3:57=exported:0"));
  EXPECT_THAT(obligationsOf("redeclared"),
              UnorderedElementsAre("null@5:42", "lifetime@5:42=exported:0"));
  EXPECT_THAT(obligationsOf("main"),
              UnorderedElementsAre(
                  "null@6:5", "null@6:61", "lifetime@6:61=exported:1",
                  "null@6:60=declared-non-null", "lifetime@6:60=opaque:1"));
  EXPECT_THAT(assumesOf("main"), ElementsAre("6:60 main(),main(argv)"));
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
  // Casting to non-null is a conversion. A pointer that may store null where
  // another trusts non-null (or the other way around) is charged.
  EXPECT_THAT(obligationsOf("viaCast"),
              UnorderedElementsAre("null@4:21", "lifetime@5:9=exported:0"));
  EXPECT_THAT(obligationsOf("aliases"),
              UnorderedElementsAre("null@8:13", "null@9:22", "null@10:15",
                                   "null@11:8"));
}

TEST_F(UnsafetyScoreExtractorTest, NonNullLeftNullOrIndeterminate) {
  extract(R"cpp(
struct S { int *_Nonnull p; };
struct T { int *_Nonnull p; T() {} };
struct U { int *_Nonnull p = nullptr; };
struct V { int *_Nonnull p; V(int *q) : p(q) {} };
S global;
void locals(int *q) {
  S s{};
  S t;
  int *_Nonnull u;
  int *_Nonnull arr[2] = {q};
  int *_Nonnull *heap = new int *_Nonnull;
  V v(q);
}
)cpp");
  // Zero- and default-initialization leave a pointer declared non-null null
  // or indeterminate.
  EXPECT_THAT(obligationsOf("global"), ElementsAre("null@6:3"));
  EXPECT_THAT(obligationsOf("T::T"), ElementsAre("null@3:29"));
  EXPECT_THAT(obligationsOf("U"), ElementsAre("null@4:30"));
  // The constructor also lets `q` escape into the object it constructs.
  EXPECT_THAT(obligationsOf("V::V"),
              ElementsAre("null@5:43", "escape@5:41=into:this"));
  EXPECT_THAT(obligationsOf("locals"),
              UnorderedElementsAre("null@8:6", "null@9:5", "null@10:17",
                                   "null@11:27", "null@11:26", "null@12:25"));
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
  EXPECT_THAT(obligationsOf("zero"), ElementsAre("null@7:15"));
}

TEST_F(UnsafetyScoreExtractorTest, NonNullEscapingFunctions) {
  extract(R"cpp(
int cb(int *_Nonnull p) { return *p; }
void take(int (*)(int *));
void takeNonNull(int (*)(int *_Nonnull));
void escapes() {
  take(cb);
  takeNonNull(cb);
  auto l = [](int *_Nonnull p) { return *p; };
  (void)l;
}
)cpp");
  // Whoever calls a function whose address escapes is not seen converting
  // its argument: the escape is charged (once per function), and converting
  // to a type that does not declare the parameter non-null too.
  EXPECT_THAT(obligationsOf("escapes"),
              UnorderedElementsAre("null@6:8", "null@6:8#1", "null@8:12"));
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
  // but `deref<int *>` drops it, so its body is charged.
  EXPECT_THAT(obligationsOf("deduced"),
              UnorderedElementsAre("null@5:12=declared-non-null",
                                   "overflow@6:13", "lifetime@6:10"));
  EXPECT_THAT(obligationsOf(declNamed("deref")),
              UnorderedElementsAre("null@3:44", "lifetime@3:44=exported:0"));
}

TEST_F(UnsafetyScoreExtractorTest, NonNullOfDeclarationsOtherUnitsSee) {
  extract(R"cpp(
int f(int *_Nonnull p);
int g(int *q);
extern int *ug;
struct S { int *_Nonnull nn; int *m; };
int *_Nonnull nret();
static int sf(int *_Nonnull p) { return *p; }
int *ret(int *a) { return a; }
void use(int *a, S *s) {
  f(a);
  g(a);
  ug = a;
  s->m = a;
  int *r = ug + (*s->nn + *nret());
}
)cpp");
  // What relies on a declaration with external linkage says so, and how the
  // translation unit sees each declaration it uses is recorded (where it is
  // declared, if it declares something non-null), with the fields of the
  // classes it has objects of or pointers to: once for the translation unit,
  // and, where they declare something non-null, by the contributor seeing
  // them, where it is charged for them.
  EXPECT_THAT(viewsOf("use"),
              UnorderedElementsAre("f()=(;*!)@2:5", "S::nn=*!@5:26",
                                   "nret()=(*!;)@6:15"));
  EXPECT_THAT(
      translationUnitViews(),
      IsSupersetOf({"f()=(;*!)", "g()=(;*)", "ug=*", "S::nn=*!", "S::m=*",
                    "nret()=(*!;)", "use()=(;*,*)", "ret()=(*;*)"}));
  EXPECT_THAT(assumesOf("use"),
              UnorderedElementsAre("14:18 S::nn", "14:27 nret()"));
  EXPECT_THAT(viewsOf("ret"), IsEmpty());
  // A definition kept for its views still says the link unit defines it.
  ASSERT_NE(summaryOf(declNamed("ret")), nullptr);
  EXPECT_TRUE(summaryOf(declNamed("ret"))->Definition);
  // Only its translation unit calls a static function.
  EXPECT_THAT(obligationsOf("sf"), ElementsAre("lifetime@7:41=exported:0"));
}

TEST_F(UnsafetyScoreExtractorTest, NullabilityViewShapes) {
  extract(R"cpp(
struct S { int *_Nonnull *pp; int *_Nonnull S::*mp; int (*fp)(int *_Nonnull, ...); int &r; };
extern int *_Nonnull arr[4];
int *_Nonnull *get(int *p, int n) __attribute__((nonnull(1)));
int *h(int *p) __attribute__((returns_nonnull));
void redecl(int *p);
void redecl(int *_Nonnull p);
void plain(int);
int use(S *s) {
  redecl(nullptr);
  plain(0);
  return **get(arr[0], 1) + *h(nullptr);
}
)cpp",
          {"-std=c++20", "-Wno-everything"});
  // Every pointer level, array elements, member pointers, the parameters
  // and result of function pointers, the attributes, and declarations that
  // differ; not what has no pointer.
  EXPECT_THAT(viewsOf("use"),
              UnorderedElementsAre("S::pp=**!@2:27", "S::mp=M*!@2:49",
                                   "S::fp=*(;*!,...)@2:59", "arr=[*!@3:22",
                                   "get()=(**!;*#,)@4:16", "h()=(*#;*)@5:6",
                                   "redecl()=(;*!)|(;*)@6:6"));
  EXPECT_THAT(translationUnitViews(),
              UnorderedElementsAre("S::pp=**!", "S::mp=M*!", "S::fp=*(;*!,...)",
                                   "S::r=&", "arr=[*!", "get()=(**!;*#,)",
                                   "h()=(*#;*)", "redecl()=(;*!)|(;*)",
                                   "use()=(;*)"));
  // What is read through a pointer relies on the declaration it comes from.
  EXPECT_THAT(assumesOf("use"),
              UnorderedElementsAre("12:16 arr", "12:10 get()", "12:29 h()"));
}

TEST_F(UnsafetyScoreExtractorTest,
       NullabilityViewsOfFunctionsWithoutPrototype) {
  extract(R"c(
int f();
int g(int *_Nonnull p);
int k(p) int *p; { return *p; }
int use(void) { return f(0) + g(0) + k(0); }
)c",
          {"-xc", "-Wno-everything"});
  // A call converts none of the arguments of a function without prototype.
  EXPECT_THAT(viewsOf("use"), ElementsAre("g()=(;*!)@3:5"));
  EXPECT_THAT(translationUnitViews(),
              IsSupersetOf({"f()=(;?)", "g()=(;*!)", "k()=(;?*)"}));
}

TEST_F(UnsafetyScoreExtractorTest, NonNullBelowTheTopLevel) {
  extract(R"cpp(
int read(int *_Nonnull *pp) { return **pp; }
int (*escape())(int *_Nonnull *) { return read; }
struct S { int *_Nonnull *pp; };
int field(S &s) { return **s.pp; }
int local(int **p) {
  int *_Nonnull *q = (int *_Nonnull *)p;
  return **q;
}
extern "C" void *memset(void *, int, unsigned long);
void wipe(S *s) { memset(s, 0, sizeof *s); }
)cpp",
          {"-std=c++20", "-Wno-everything"});
  // The callers of `read` convert their arguments to `int *_Nonnull *`, so
  // `**pp` relies on every translation unit seeing `read` so (and so do the
  // callers outside the link unit); where its name escapes, what is read
  // through `pp` is charged.
  EXPECT_THAT(assumesOf("read"), ElementsAre("2:38 read(),read(pp)"));
  EXPECT_THAT(trustedParamsOf("read"), ElementsAre(0u));
  EXPECT_THAT(obligationsOf("escape"), ElementsAre("null@3:43"));
  EXPECT_THAT(assumesOf("field"), ElementsAre("5:26 S::pp"));
  // A pointer a cast makes is charged where it is made.
  EXPECT_THAT(obligationsOf("local"),
              UnorderedElementsAre("null@7:22", "null@8:11",
                                   "lifetime@8:11=exported:0",
                                   "lifetime@8:10=opaque:0"));
  // Code with a pointer to `S` records how it sees its fields.
  EXPECT_THAT(viewsOf("wipe"), ElementsAre("S::pp=**!@4:27"));
  EXPECT_THAT(translationUnitViews(), Contains("wipe()=(;*)"));
}

TEST_F(UnsafetyScoreExtractorTest, DeclarationsOpenToCodeOutsideTheLinkUnit) {
  extract(R"cpp(
# 1 "api.h" 1
extern int *_Nonnull exported;
struct Api { int *_Nonnull p; int *q; };
struct __attribute__((visibility("hidden"))) Hidden { int *_Nonnull p; };
# 6 "input.cc" 2
static int x;
int *_Nonnull exported = &x;
static int *_Nonnull internal = &x;
struct Local { int *_Nonnull p; };
int use(Api &a, Hidden &h, Local &l) { return *a.p + *h.p + *l.p + *internal; }
)cpp",
          {"-std=c++20", "-Wno-everything"});
  // An exported global and the fields of a visible class of a header that
  // are declared non-null; not those of a hidden class or one of the main
  // file, nor a static global.
  auto Open = [&](StringRef Name) {
    std::vector<unsigned> Lines;
    if (const UnsafetyScoreEntitySummary *S = summaryOf(declNamed(Name)))
      for (const DeclarationLocation &L : S->OpenNonNull)
        Lines.push_back(L.Line);
    return Lines;
  };
  EXPECT_THAT(Open("exported"), ElementsAre(8u));
  EXPECT_THAT(Open("Api"), ElementsAre(4u));
  EXPECT_THAT(Open("Hidden"), IsEmpty());
  EXPECT_THAT(Open("Local"), IsEmpty());
  EXPECT_THAT(Open("internal"), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, NonNullParametersOfMethods) {
  extract(R"cpp(
struct B { virtual int f(int *_Nonnull p); virtual int *g(); };
struct D : B {
  int f(int *_Nonnull p) override { return *p; }
  int *g() override { return nullptr; }
};
int both(int *_Nonnull p, int *_Nonnull q) { return *p; }
)cpp");
  // A call through B converts to what B declares: the override relies on
  // both declarations. Defining an override records how the methods it
  // overrides are seen, whose returns its returns convert to.
  EXPECT_THAT(assumesOf("D::f"),
              ElementsAre("4:44 B::f(),B::f(p),D::f(),D::f(p)"));
  EXPECT_THAT(trustedParamsOf("D::f"), ElementsAre(0u));
  EXPECT_THAT(viewsOf("D::g"), IsEmpty());
  EXPECT_THAT(translationUnitViews(),
              IsSupersetOf({"B::g()=(*;)", "D::g()=(*;)"}));
  EXPECT_THAT(trustedParamsOf("both"), ElementsAre(0u));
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
  // A block not called at once may be called by what does not convert to
  // its parameters; viewing it as `void *` loses them.
  EXPECT_THAT(obligationsOf("blocks"),
              UnorderedElementsAre("null@4:29", "lifetime@4:57", "null@5:8",
                                   "null@6:37", "lifetime@6:31"));
  // The block called at once is code of the function: what it does with its
  // argument is charged in it, not as an indirect call's.
}

TEST_F(UnsafetyScoreExtractorTest, NonNullBlocksAsObjects) {
  extract(R"objc(
@interface Obj
- (void)take:(void (^)(int *_Nonnull))b;
@end
void keep(id);
void blocks(Obj *o, int (^b)(int *_Nonnull)) {
  keep(b);
  [o take:^(int *_Nonnull p) { (void)*p; }];
}
)objc",
          {"-xobjective-c", "-fblocks", "-Wno-everything"});
  // Viewing a block as an object loses its parameters; a block given to a
  // method (which is not scored) escapes.
  EXPECT_THAT(obligationsOf("blocks"),
              UnorderedElementsAre("null@7:8", "null@8:11", "lifetime@8:38"));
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
  // initializing one does; `q` is known to be non-null after that.
  EXPECT_THAT(obligationsOf("bad"), ElementsAre("null@6:44"));
  EXPECT_THAT(obligationsOf("refs"),
              UnorderedElementsAre("null@8:28", "null@9:7=known-non-null",
                                   "null@10:23=declared-non-null",
                                   "lifetime@10:10=opaque:0", "overflow@10:13",
                                   "lifetime@10:15", "overflow@10:21",
                                   "lifetime@10:23=opaque:0"));
}

TEST_F(UnsafetyScoreExtractorTest, NonNullInAnonymousStructs) {
  extract(R"cpp(
static int x;
struct T { struct { int *_Nonnull p; }; T() {} };
struct U { union { int *_Nonnull p; int i; }; U() {} };
struct V { struct { int *_Nonnull p; }; V() : p(&x) {} };
)cpp");
  EXPECT_THAT(obligationsOf("T::T"), ElementsAre("null@3:41"));
  EXPECT_THAT(obligationsOf("U::U"), ElementsAre("null@4:47"));
  EXPECT_THAT(obligationsOf("V::V"), ElementsAre("null@5:49=known-non-null",
                                                 "escape@5:47=static-storage"));
}

TEST_F(UnsafetyScoreExtractorTest, NonNullReadBeforeInitialized) {
  extract(R"cpp(
static int x;
static int self() {
  int *_Nonnull p = p;
  return *p;
}
struct M {
  int *_Nonnull a, *_Nonnull b;
  M(int *_Nonnull v) : a(b), b(v) {}
};
struct N {
  int *_Nonnull a = b;
  int *_Nonnull b = &x;
};
)cpp",
          {"-std=c++20", "-Wno-everything"});
  // Clang's uninitialized-values analysis finds the self-initialization;
  // members are initialized in order.
  EXPECT_THAT(obligationsOf("self"),
              UnorderedElementsAre("null@4:21", "null@5:10=known-non-null",
                                   "lifetime@5:10"));
  // What the members are initialized with escapes into the object: `this`
  // is the constructor's own concern, `v` its callers'.
  EXPECT_THAT(obligationsOf("M::M"),
              UnorderedElementsAre("null@9:26", "null@9:32=declared-non-null",
                                   "escape@9:24=into:this",
                                   "escape@9:30=into:this"));
  EXPECT_THAT(obligationsOf("N"),
              UnorderedElementsAre("null@12:21", "null@13:21=known-non-null"));
}

TEST_F(UnsafetyScoreExtractorTest, NonNullJumpedOver) {
  extract(R"c(
static int jump(int c) {
  int x = 0;
  if (c)
    goto L;
  int *_Nonnull p = &x;
L:
  return *p;
}
)c",
          {"-xc", "-Wno-everything"});
  EXPECT_THAT(obligationsOf("jump"),
              UnorderedElementsAre("null@6:21=known-non-null", "null@8:10",
                                   "lifetime@8:10"));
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
                  "bounds@3:9=exported:0", "bounds@4:4=exported:0",
                  "bounds@5:5=exported:0", "null@6:9",
                  "lifetime@6:9=exported:1", "bounds@6:13=opaque:1",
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
  // The return is only checked when every parameter declared non-null is
  // non-null on entry, which the conversions of the callers ensure; a
  // constant evaluation checks nothing.
  EXPECT_THAT(obligationsOf("trusted"), ElementsAre("null@3:49=sanitizer"));
  EXPECT_THAT(assumesOf("trusted"), ElementsAre("3:49 trusted(),trusted(p)"));
  EXPECT_THAT(obligationsOf("untrusted"), ElementsAre("null@5:51"));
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
  // The attribute is checked instead of the type: the check recovers.
  EXPECT_THAT(obligationsOf("conversions"), ElementsAre("null@4:27"));
}

TEST_F(UnsafetyScoreExtractorTest, FlowNullabilityModel) {
  extract(R"cpp(
# 1 "box.h" 1 3
template <class T> struct Box { T v; T &get() { return v; } };
# 4 "input.cc" 2
struct H { int *p; };
void take(int *_Nonnull);
extern int w __attribute__((weak));
void field(H h, int x) {
  h.p = &x; H k = h;
  take(k.p);
}
void loop(H h, int x, int n) {
  h.p = &x;
  for (int i = 0; i < n; ++i)
    take(h.p);
}
void weak(H h) {
  h.p = &w;
  take(h.p);
}
void untrusted(H h, Box<int *_Nonnull> &b) {
  h.p = b.get();
  take(h.p);
}
)cpp");
  // Only the dataflow model follows the field through the copy; it does not
  // analyze loops, nor functions where it would trust more than the score
  // does.
  EXPECT_THAT(obligationsOf("field"),
              ElementsAre("null@10:8=flow-nullability"));
  EXPECT_THAT(obligationsOf("loop"),
              UnorderedElementsAre("overflow@14:26", "null@15:10"));
  EXPECT_THAT(obligationsOf("weak"), ElementsAre("null@19:8"));
  EXPECT_THAT(obligationsOf("untrusted"), ElementsAre("null@23:8"));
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
                  "operator:B::operator[]@21:6 0:forwards=2 this:forwards=0",
                  "direct:B::s@22:3 0:forwards=2",
                  "constructor:C::C@23:5 0:forwards=2 this:own",
                  "operator:operator==@25:5 1:forwards=2"));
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
  // An indirect call records nothing about its arguments: what its callee
  // may do with them is charged at the argument, per level of indirection,
  // as Lifetime, Bounds and Escape obligations of the caller. Without the
  // lifetime safety analysis, no argument is known to be live. The argument
  // `p` is the caller's parameter: exported to its callers (that the callee
  // may end it is its own, as for a known callee). The object a reference
  // designates (`x`, and `s` for the call through a member pointer) is neither
  // dereferenced nor indexed, as a reference parameter is not in a body: it may
  // only escape. Null passes nothing.
  EXPECT_THAT(callsOf("calls"),
              ElementsAre("indirect@14:3", "indirect@15:7", "indirect@16:3"));
  std::vector<std::string> O = obligationsOf("calls");
  EXPECT_THAT(lifetimes(O),
              ElementsAre("lifetime@14:6", "lifetime@14:10", "lifetime@14:10#1",
                          "lifetime@15:6=exported:4"));
  EXPECT_THAT(ofCategory(O, "bounds"),
              ElementsAre("bounds@14:6", "bounds@14:10", "bounds@14:10#1",
                          "bounds@15:6=exported:4"));
  EXPECT_THAT(ofCategory(O, "escape"),
              ElementsAre("escape@14:6", "escape@14:10", "escape@14:10#1",
                          "escape@14:14", "escape@15:6=exported:4",
                          "escape@16:4=exported:3"));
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
  // Only the outer level of an argument is ever protected, and only its
  // Lifetime obligation: a local may not outlive where the callee stores it.
  EXPECT_THAT(lifetimes(obligationsOf("calls")),
              ElementsAre("lifetime@5:6=lifetime-safety",
                          "lifetime@5:10=lifetime-safety", "lifetime@5:10#1"));
  EXPECT_THAT(ofCategory(obligationsOf("calls"), "escape"),
              ElementsAre("escape@5:6", "escape@5:10", "escape@5:10#1"));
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
  EXPECT_EQ(summaryOf(declNamed("empty")), nullptr);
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
  // member call; a parameter is protected by the callers.
  EXPECT_THAT(callsOf("protectedArg"),
              ElementsAre("constructor:RefPtr<Node>::RefPtr@45:23 this:own",
                          "direct:callee@46:3 0:if:webkit-ref-counted",
                          "direct:RefPtr<Node>::get@46:15"));
  EXPECT_THAT(callsOf("temporaryArg"),
              ElementsAre("direct:callee@48:23 0:if:webkit-ref-counted",
                          "direct:RefPtr<Node>::get@48:54",
                          "constructor:RefPtr<Node>::RefPtr@48:30 this:own"));
  // If the checker would report it, it is in an excluded file.
  EXPECT_THAT(callsOf("reportedArg"),
              ElementsAre("direct:callee@49:22 0:if:webkit-ref-counted"));
  EXPECT_THAT(callsOf("forwardedArg"),
              ElementsAre("direct:callee@50:30 0:forwards=0"));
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
)cpp");
  EXPECT_THAT(obligationsOf("arithmetic"),
              UnorderedElementsAre("bounds@3:37=exported:0", "null@3:33",
                                   "lifetime@3:33=exported:0"));
  EXPECT_THAT(obligationsOf("conditional"),
              ElementsAre("null@4:42", "lifetime@4:42=exported:0"));
  EXPECT_THAT(obligationsOf("self"),
              ElementsAre("null@5:34", "lifetime@5:34=exported:0"));
  // An alias may change it: what the caller knows does not decide it, but
  // it is still charged at the calls.
  EXPECT_THAT(obligationsOf("addressTaken"),
              ElementsAre("null@6:45", "lifetime@6:45=opaque:0"));
  EXPECT_THAT(obligationsOf("reference"),
              ElementsAre("null@7:39", "lifetime@7:39=exported:0"));
  // The capture is charged where the lambda is called; capturing `p` makes
  // what the caller knows about it not decide `*p` (the lambda may run later).
  EXPECT_THAT(obligationsOf("operator()"),
              ElementsAre("null@8:46", "lifetime@8:46=opaque"));
  EXPECT_THAT(
      obligationsOf("captured"),
      ElementsAre("overflow@8:64", "null@8:66", "lifetime@8:66=opaque:0"));
  EXPECT_THAT(obligationsOf("aggregate"),
              ElementsAre("null@9:62", "lifetime@9:62=opaque:0"));
  // Several parameters: charged at each call, whatever it knows.
  EXPECT_THAT(obligationsOf("either"),
              ElementsAre("null@10:45", "lifetime@10:45=opaque"));
  // Loaded through the parameter: provided by the caller, not decided by it.
  EXPECT_THAT(obligationsOf("loaded"),
              UnorderedElementsAre("null@11:28", "lifetime@11:28=exported:0",
                                   "null@11:34", "lifetime@11:34=opaque:0"));
}

TEST_F(UnsafetyScoreExtractorTest, CoroutinesDoNotExportLifetimes) {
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
)cpp");
  // The caller's object may have ended when the coroutine resumes.
  EXPECT_THAT(obligationsOf("co"),
              testing::IsSupersetOf({"null@30:13", "lifetime@30:13=opaque:0"}));
}

TEST_F(UnsafetyScoreExtractorTest, CalleeEndingItsArgument) {
  extract(R"cpp(
struct S { int m; ~S(); void reset(); int get() const; };
int destroyed(S *p) { p->~S(); return p->m; }
int deleted(S *p) { int m = p->m; delete p; return m; }
int other(S *a, S *b) { a->~S(); return b->m; }
int constCall(S *p) { return p->get() + p->m; }
void two(S *, S *);
void distinct() { S x, y; two(&x, &y); }
void same() { S x; two(&x, &x); }
void object(S *);
void viaObject() { S x; x.reset(); object(&x); }
)cpp",
          LifetimeSafetyArgs);
  // Ending the object through the parameter: the callers cannot vouch for
  // its lifetime. The analysis is flow-insensitive.
  EXPECT_THAT(lifetimes(obligationsOf("destroyed")),
              ElementsAre("lifetime@3:24=opaque:0", "lifetime@3:40=opaque:0"));
  EXPECT_THAT(lifetimes(obligationsOf("deleted")),
              ElementsAre("lifetime@4:30=opaque:0"));
  // The callee ends another parameter: the caller must not pass the same
  // object twice.
  EXPECT_THAT(
      lifetimes(obligationsOf("other")),
      ElementsAre("lifetime@5:26=opaque:0", "lifetime@5:42=exported:1"));
  EXPECT_THAT(
      lifetimes(obligationsOf("constCall")),
      ElementsAre("lifetime@6:31=exported:0", "lifetime@6:42=exported:0"));
  EXPECT_THAT(callsOf("distinct"),
              ElementsAre("direct:two@8:27 0:live,own 1:live,own"));
  EXPECT_THAT(callsOf("same"), ElementsAre("direct:two@9:20 0:own 1:own"));
  EXPECT_THAT(callsOf("viaObject"),
              ElementsAre("direct:S::reset@11:27 this:own",
                          "direct:object@11:36 0:own"));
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
  // call does not forward it (conservatively: it is charged at this call).
  EXPECT_THAT(callsOf("parameter"),
              ElementsAre(testing::Not(testing::HasSubstr("forwards"))));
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
  EXPECT_THAT(addressTakenOf("sorted"), ElementsAre("Cmp::operator()"));
  EXPECT_THAT(addressTakenOf("hashed"),
              ElementsAre("std::hash<Key>::operator()"));
  EXPECT_THAT(addressTakenOf("adl"), ElementsAre("process"));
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
  EXPECT_THAT(CallsOfCtor(0), ElementsAre("constructor:M::M"));
  EXPECT_THAT(CallsOfCtor(1), ElementsAre("constructor:M::M"));
  EXPECT_THAT(obligationsOf("Outer"),
              ElementsAre("null@6:11", "lifetime@6:11"));
  // The implicit constructor of `Holder` calls `M::M` where `h` is made.
  EXPECT_THAT(callsOf("make"), ElementsAre("constructor:M::M@12:22 this:own"));
  // An inheriting constructor stands for the one it inherits.
  EXPECT_THAT(
      callsOf("inherit"),
      ElementsAre("constructor:Base::Base@15:32 0:forwards=0 this:own"));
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
  for (CallKind K : {CallKind::Direct, CallKind::Virtual, CallKind::Operator,
                     CallKind::Constructor, CallKind::Indirect})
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
    S += "?" + toString(C.By).str() + (C.Suppressed ? "!" : "");
  return S;
}

TEST(UnsafetyScoreMergeTest, WorstVerdictWins) {
  ConditionalVerdict RefCounted{Mechanism::WebKitRefCounted, false};
  std::vector<std::pair<Mechanism, std::vector<ConditionalVerdict>>> Order = {
      {Mechanism::None, {}},
      {Mechanism::SafeBuffersOptOut, {}},
      {Mechanism::None, {RefCounted}},
      {Mechanism::Sanitizer, {}},
      {Mechanism::KnownNonNull, {}}};
  // From worst to best; whichever comes first, the worse is kept, but a
  // suppressed and a conditional copy merge to the conditional, suppressed.
  for (size_t I = 0; I < Order.size(); ++I)
    for (size_t J = I; J < Order.size(); ++J) {
      if (I == 1 && J == 2)
        continue;
      std::string Expected = merged(Order[I].first, Order[I].second,
                                    Order[I].first, Order[I].second);
      EXPECT_EQ(merged(Order[I].first, Order[I].second, Order[J].first,
                       Order[J].second),
                Expected);
      EXPECT_EQ(merged(Order[J].first, Order[J].second, Order[I].first,
                       Order[I].second),
                Expected);
    }
  EXPECT_EQ(
      merged(Mechanism::SafeBuffersOptOut, {}, Mechanism::None, {RefCounted}),
      "none?webkit-ref-counted!");
  EXPECT_EQ(
      merged(Mechanism::None, {RefCounted}, Mechanism::SafeBuffersOptOut, {}),
      "none?webkit-ref-counted!");
  // An exported copy counts as unsafe; one charged in the body is kept.
  EXPECT_EQ(merged(Mechanism::Exported, {}, Mechanism::None, {}), "none");
  EXPECT_EQ(merged(Mechanism::Exported, {}, Mechanism::Sanitizer, {}),
            "exported");
}

TEST(UnsafetyScoreMergeTest, ConditionalsSurviveOnlyIfEveryCopyHasThem) {
  ConditionalVerdict RefCounted{Mechanism::WebKitRefCounted, false};
  ConditionalVerdict Checked{Mechanism::WebKitChecked, false};
  ConditionalVerdict SuppressedRefCounted{Mechanism::WebKitRefCounted, true};
  EXPECT_EQ(merged(Mechanism::None, {RefCounted, Checked}, Mechanism::None,
                   {RefCounted}),
            "none?webkit-ref-counted");
  // A configuration in which each is decided by another mechanism: unsafe.
  EXPECT_EQ(merged(Mechanism::None, {RefCounted}, Mechanism::None, {Checked}),
            "none");
  EXPECT_EQ(merged(Mechanism::None, {RefCounted}, Mechanism::None,
                   {SuppressedRefCounted}),
            "none?webkit-ref-counted!");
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
      S.NameFile = 0;
      S.Definition = FunctionDefinition();
      S.Definition->setLocation({0, Line, 5, 0});
      CheckedAnnotation A;
      A.At = {0, Line, 12, 0};
      S.Definition->Annotations = {A};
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
    ASSERT_TRUE(AB.NameFile);
    EXPECT_EQ(*AB.NameFile, 0u);
    EXPECT_EQ(AB.NameFilesElsewhere, (std::vector<unsigned>{1}));
    EXPECT_EQ(AB.Definition->getLocation(),
              (DeclarationLocation{0, LineOf[0], 5, 0}));
    EXPECT_EQ(AB.Definition->Elsewhere,
              (std::vector<DeclarationLocation>{{1, LineOf[1], 5, 0}}));
    EXPECT_EQ(AB.Definition->Annotations[0].AtElsewhere,
              (std::vector<DeclarationLocation>{{1, LineOf[1], 12, 0}}));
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

TEST(UnsafetyScoreSummaryMergeTest, NullabilityAssumptionsAndViews) {
  constexpr auto Null = ObligationCategory::Null;
  EntityIdTable Ids;
  EntityId P = Ids.getId(EntityName("f", "1", {}));
  EntityId G = Ids.getId(EntityName("g", "", {}));
  UnsafetyScoreEntitySummary A, B;
  A.Files = {fileEntity("a.cpp")};
  B.Files = {fileEntity("b.h"), fileEntity("a.cpp")};
  // Decided by what declarations say in both copies, relying on different
  // ones: the merged copy relies on both. Unsafe in one copy: on none.
  // Trapped in one copy that relies on nothing, discharged in the other: on
  // what the trapped one relies on.
  A.Obligations.push_back({Null, 0, 3, 5});
  A.Obligations.back().By = Mechanism::DeclaredNonNull;
  A.Obligations.back().Assumes = {P};
  B.Obligations.push_back({Null, 1, 3, 5});
  B.Obligations.back().By = Mechanism::KnownNonNull;
  B.Obligations.back().Assumes = {G};
  A.Obligations.push_back({Null, 0, 4, 5});
  A.Obligations.back().By = Mechanism::DeclaredNonNull;
  A.Obligations.back().Assumes = {P};
  B.Obligations.push_back({Null, 1, 4, 5});
  A.Obligations.push_back({Null, 0, 5, 5});
  A.Obligations.back().By = Mechanism::DeclaredNonNull;
  A.Obligations.back().Assumes = {P};
  B.Obligations.push_back({Null, 1, 5, 5});
  B.Obligations.back().By = Mechanism::Sanitizer;
  A.Views = {{G, "*!", DeclarationLocation{0, 1, 5}}};
  B.Views = {{G, "*"}, {P, "(;*!)", DeclarationLocation{1, 2, 3}}};
  A.OpenNonNull = {{0, 1, 2}};
  B.OpenNonNull = {{0, 7, 2}, {1, 1, 2}};
  A.Definition = FunctionDefinition();
  A.Definition->TrustedParams = {1};
  B.Definition = FunctionDefinition();
  B.Definition->TrustedParams = {0};

  UnsafetyScoreEntitySummary AB = A, BA = B;
  mergeSummaries(AB, B);
  mergeSummaries(BA, A);
  EXPECT_EQ(AB, BA);
  ASSERT_EQ(AB.Files,
            (std::vector<EntityId>{fileEntity("a.cpp"), fileEntity("b.h")}));
  ASSERT_EQ(AB.Obligations.size(), 3u);
  EXPECT_EQ(AB.Obligations[0].By, Mechanism::KnownNonNull);
  EXPECT_EQ(AB.Obligations[0].Assumes,
            (std::vector<EntityId>{std::min(P, G), std::max(P, G)}));
  EXPECT_EQ(AB.Obligations[1].By, Mechanism::None);
  EXPECT_TRUE(AB.Obligations[1].Assumes.empty());
  EXPECT_EQ(AB.Obligations[2].By, Mechanism::Sanitizer);
  EXPECT_TRUE(AB.Obligations[2].Assumes.empty());
  // Both views of g are kept: they differ. Their places are in the merged
  // files.
  std::vector<NullabilityView> Views{
      {G, "*"},
      {G, "*!", DeclarationLocation{0, 1, 5}},
      {P, "(;*!)", DeclarationLocation{0, 2, 3}}};
  llvm::sort(Views);
  EXPECT_EQ(AB.Views, Views);
  EXPECT_EQ(AB.OpenNonNull,
            (std::vector<DeclarationLocation>{{0, 1, 2}, {1, 7, 2}}));
  EXPECT_EQ(AB.Definition->TrustedParams, (std::vector<unsigned>{0, 1}));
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
  Call.ContractOrdinal = 1;
  Call.Arguments = {known(0, Mechanism::StaticStorage)};
  A.Calls.push_back(Call);
  Call.Kind = CallKind::Virtual;
  Call.ContractOrdinal = 0;
  Call.Arguments = {known(0, Mechanism::StaticStorage), forwards(2, 0)};
  B.Calls.push_back(Call);
  UnsafetyScoreEntitySummary AB = A, BA = B;
  mergeSummaries(AB, B);
  mergeSummaries(BA, A);
  EXPECT_EQ(AB, BA);
  ASSERT_EQ(AB.Calls.size(), 1u);
  EXPECT_EQ(AB.Calls[0].Kind, CallKind::Virtual);
  EXPECT_EQ(AB.Calls[0].ContractOrdinal, 0u);
  ASSERT_EQ(AB.Calls[0].Arguments.size(), 1u);
  EXPECT_EQ(AB.Calls[0].Arguments[0].Escape, Mechanism::StaticStorage);
}

TEST(UnsafetyScoreSummaryMergeTest, VirtualKnowsLessThanOperator) {
  // CallKind orders Operator after Virtual; the virtual copy is the worse.
  EntityIdTable Ids;
  EntityId G = Ids.getId(EntityName("g", "", {}));
  UnsafetyScoreEntitySummary A, B;
  A.Files = B.Files = {fileEntity("a.cpp")};
  A.Calls.push_back({CallKind::Operator, G, 0, 4, 2});
  B.Calls.push_back({CallKind::Virtual, G, 0, 4, 2});
  UnsafetyScoreEntitySummary AB = A, BA = B;
  mergeSummaries(AB, B);
  mergeSummaries(BA, A);
  EXPECT_EQ(AB, BA);
  ASSERT_EQ(AB.Calls.size(), 1u);
  EXPECT_EQ(AB.Calls[0].Kind, CallKind::Virtual);
}

TEST(UnsafetyScoreSummaryMergeTest, OpaqueCopiesDependOnEitherParameters) {
  constexpr auto Lifetime = ObligationCategory::Lifetime;
  UnsafetyScoreEntitySummary A, B;
  A.Files = B.Files = {fileEntity("a.cpp")};
  Obligation O{Lifetime, 0, 2, 1};
  O.By = Mechanism::Exported;
  O.Param = 2;
  A.Obligations.push_back(O);
  O.Export = ExportKind::Opaque;
  O.Param = std::nullopt;
  O.Params = {0, 1};
  B.Obligations.push_back(O);
  UnsafetyScoreEntitySummary AB = A, BA = B;
  mergeSummaries(AB, B);
  mergeSummaries(BA, A);
  EXPECT_EQ(AB, BA);
  ASSERT_EQ(AB.Obligations.size(), 1u);
  EXPECT_EQ(AB.Obligations[0].Export, ExportKind::Opaque);
  EXPECT_EQ(AB.Obligations[0].Param, std::nullopt);
  EXPECT_EQ(AB.Obligations[0].Params, (std::vector<unsigned>{0, 1, 2}));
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
  // The `shared_ptr` parameters are objects passed by value (aggregates
  // here, whose fields are the caller's: argument exports); nothing at a
  // call decides a cast.
  EXPECT_THAT(castsAmong(obligationsOf("casts")),
              ElementsAre("cast@41:9=exported:0", "cast@43:9=exported:2",
                          "cast@46:9=exported:4", "cast@48:9=exported:3"));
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
  // an object of the same type, is not.
  EXPECT_THAT(castsAmong(obligationsOf("copies")),
              ElementsAre("cast@7:3=exported:1", "cast@9:3=exported:2",
                          "cast@10:3=exported:3", "cast@15:3=exported:1",
                          "cast@16:3=exported:5", "cast@17:3=exported:1"));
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
              ElementsAre("cast@7:3=exported:3", "cast@8:3=exported:3"));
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

TEST_F(UnsafetyScoreExtractorTest, StandardAlgorithmsCopyingIntoBytes) {
  extract(R"cpp(
# 1 "algorithm.h" 3
namespace std {
template <class In, class Out> Out copy(In first, In last, Out out) {
  while (first != last)
    *out++ = *first++;
  return out;
}
template <class In, class N, class Out> Out copy_n(In first, N n, Out out) {
  for (; n > 0; --n)
    *out++ = *first++;
  return out;
}
template <class C> struct char_traits {
  static C *copy(C *d, const C *s, unsigned long n) {
    for (unsigned long i = 0; i < n; ++i)
      d[i] = s[i];
    return d;
  }
};
namespace ranges {
struct __copy {
  template <class In, class Out> Out operator()(In f, In l, Out o) const {
    while (f != l)
      *o++ = *f++;
    return o;
  }
};
inline namespace __cpo {
inline constexpr __copy copy{};
}
}
}
# 34 "input.cc" 2
struct B {};
struct D : B {};
void algorithms(long l, const char *bytes, int **pp, D **dd) {
  int *p;
  std::copy((char *)&l, (char *)&l + sizeof l, (char *)&p);
  std::copy_n(bytes, sizeof p, (char *)&p);
  std::char_traits<char>::copy((char *)&p, bytes, sizeof p);
  std::ranges::copy((char *)&l, (char *)&l + sizeof l, (char *)&p);
  std::copy((char *)pp, (char *)(pp + 1), (char *)&p);
  char buf[8];
  std::copy((char *)&p, (char *)&p + sizeof p, buf);
  B *bs[1];
  std::copy(dd, dd + 1, bs);
}
)cpp");
  // Copying bytes into an object viewed as bytes is copying them as
  // `memcpy` does; copying into bytes, or elements of another type that
  // their assignment converts to, is not. The call of the `std::ranges` object
  // is located at its parenthesis, as other operator calls are.
  EXPECT_THAT(castsAmong(obligationsOf("algorithms")),
              ElementsAre("cast@39:3", "cast@40:3=exported:1",
                          "cast@41:3=exported:1", "cast@42:66"));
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

TEST_F(UnsafetyScoreExtractorTest, LifetimeSafetyResultsOfAssignmentsAlias) {
  extract(R"cpp(
int assigned() {
  int x = 1;
  int *p = &x;
  int **pp = &(p = &x);
  { int y = 2; *pp = &y; }
  return *p;
}
int incremented() {
  int a[2] = {};
  int *p = a;
  int *&r = ++p;
  { int y = 2; r = &y; }
  return *p;
}
int assembly() {
  int x = 0;
  int *p = &x;
  asm("" : : "r"(&x));
  return *p;
}
)cpp",
          LifetimeSafetyArgs);
  // `*p` after the assignment through the alias.
  EXPECT_THAT(lifetimes(obligationsOf("assigned")),
              testing::Contains("lifetime@7:10"));
  EXPECT_THAT(lifetimes(obligationsOf("incremented")),
              testing::Contains("lifetime@14:10"));
  EXPECT_NOT_PROVEN("assembly");
}

TEST_F(UnsafetyScoreExtractorTest, EndingsThroughMemberPointerCalls) {
  extract(R"cpp(
struct T { int m; };
struct S { void kill(T &); };
int boundMember(T *p, S s, void (S::*k)(T &)) { (s.*k)(*p); return p->m; }
)cpp");
  // `k` may end `*p`, through the reference it is given.
  std::vector<std::string> Lifetimes = lifetimes(obligationsOf("boundMember"));
  EXPECT_THAT(Lifetimes, testing::Not(IsEmpty()));
  for (const std::string &O : Lifetimes)
    EXPECT_THAT(O, testing::HasSubstr("opaque"));
}

TEST_F(UnsafetyScoreExtractorTest, EndingsThroughCopies) {
  extract(R"cpp(
struct [[gsl::Pointer(int)]] View { View(const int *p); const int *p; };
void kill(View);
int view(int *p) { View v(p); kill(v); return *p; }
int byLambda(int *p) { [p]() { delete p; }(); return *p; }
struct Plain { int v; };
void observe(Plain);
int plain(int *p) { observe(Plain{*p}); return *p; }
)cpp");
  // A copy of a view of the pointer, or a lambda capturing it, may end what
  // it points to.
  for (const char *Name : {"view", "byLambda"}) {
    std::vector<std::string> Lifetimes = lifetimes(obligationsOf(Name));
    EXPECT_THAT(Lifetimes, testing::Not(IsEmpty())) << Name;
    for (const std::string &O : Lifetimes)
      EXPECT_THAT(O, testing::HasSubstr("opaque")) << Name;
  }
  // A copy holding no pointer cannot.
  for (const std::string &O : lifetimes(obligationsOf("plain")))
    EXPECT_THAT(O, testing::HasSubstr("exported:0"));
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

TEST_F(UnsafetyScoreExtractorTest, IndirectCallsSeePointersInPointees) {
  extract(R"cpp(
struct Box { int *p; };
struct Deep { int *a[4]; };
void viaPointer(void (*fp)(Box *), int *d) { Box b{d}; fp(&b); }
void viaArray(void (*fp)(Deep), Deep d) { fp(d); }
)cpp");
  // The pointer passed, and the one in what it points to; the pointers in an
  // array held by value (one level for the elements). What a by-value
  // parameter holds is up to the callers: exported, opaque.
  EXPECT_THAT(lifetimes(obligationsOf("viaPointer")),
              ElementsAre("lifetime@4:59", "lifetime@4:59#1"));
  EXPECT_THAT(lifetimes(obligationsOf("viaArray")),
              ElementsAre("lifetime@5:46=opaque:1"));
}

TEST_F(UnsafetyScoreExtractorTest, IndirectCallsChargeEachPointerField) {
  extract(R"cpp(
struct Pair { int *a; const char *b; };
void local(void (*fp)(Pair)) { int x; Pair p{&x, "s"}; fp(p); }
void param(void (*fp)(Pair), Pair p) { fp(p); }
void ref(void (*fp)(const Pair &), const Pair &p) { fp(p); }
)cpp");
  // Two pointer fields: two levels, each a Lifetime, a Bounds and an Escape
  // obligation. Nothing below the outer level is decided by the argument.
  std::vector<std::string> O = obligationsOf("local");
  EXPECT_THAT(lifetimes(O), ElementsAre("lifetime@3:59", "lifetime@3:59#1"));
  EXPECT_THAT(ofCategory(O, "bounds"),
              ElementsAre("bounds@3:59", "bounds@3:59#1"));
  EXPECT_THAT(ofCategory(O, "escape"),
              ElementsAre("escape@3:59", "escape@3:59#1"));
  // What a parameter holds is up to the callers.
  EXPECT_THAT(obligationsOf("param"),
              ElementsAre("lifetime@4:43=opaque:1", "bounds@4:43=opaque:1",
                          "escape@4:43=opaque:1", "lifetime@4:43#1=opaque:1",
                          "bounds@4:43#1=opaque:1", "escape@4:43#1=opaque:1"));
  // A reference is one more level: the object it designates, which is the
  // caller's argument exactly, and which may only escape (a reference
  // parameter is neither dereferenced nor indexed).
  EXPECT_THAT(
      lifetimes(obligationsOf("ref")),
      ElementsAre("lifetime@5:56=opaque:1", "lifetime@5:56#1=opaque:1"));
  EXPECT_THAT(ofCategory(obligationsOf("ref"), "escape"),
              ElementsAre("escape@5:56=exported:1", "escape@5:56#1=opaque:1",
                          "escape@5:56#2=opaque:1"));
}

TEST_F(UnsafetyScoreExtractorTest, IndirectCallsLevelsAreBounded) {
  extract(R"cpp(
struct Node { Node *next; int *value; };
struct Owner { int **p; };
namespace std {
template <class T> struct [[gsl::Owner]] vector { T *data; };
template <class T> struct unique_ptr { T *ptr; };
} // namespace std
void cycle(void (*fp)(Node)) { Node n{}; fp(n); }
void owners(void (*fp)(std::vector<int *>, std::unique_ptr<Node>,
                       std::vector<int>)) {
  fp({}, {}, {});
}
)cpp");
  // A class holding itself again through a pointer counts as one more: the
  // pointer to the next node and its pointee, and the value.
  EXPECT_THAT(
      lifetimes(obligationsOf("cycle")),
      ElementsAre("lifetime@8:45", "lifetime@8:45#1", "lifetime@8:45#2"));
  // An owner counts what it holds, not the pointer to it it owns.
  EXPECT_THAT(lifetimes(obligationsOf("owners")),
              ElementsAre("lifetime@11:6", "lifetime@11:10", "lifetime@11:10#1",
                          "lifetime@11:10#2"));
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
  // given (only its outer level) is decided, not exported. That the callee
  // may end the object it is given is the callee's own: the lifetime of what
  // the call passes is decided by what it passes.
  EXPECT_THAT(obligationsOf("calls"),
              ElementsAre("lifetime@3:6=exported:1", "bounds@3:6=exported:1",
                          "escape@3:6=unchecked-annotation",
                          "lifetime@3:9=exported:1", "bounds@3:9=exported:1",
                          "escape@3:9=exported:1"));
  EXPECT_THAT(trustsOf("calls"), ElementsAre("escape@3:6 calls::fp@2:19"));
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
  // result, an array element) is not credited. Only the outer level of the
  // argument is decided; what proves an escape harmless (a pointer to static
  // storage) is preferred to the annotation.
  EXPECT_THAT(ofCategory(obligationsOf("calls"), "escape"),
              ElementsAre("escape@11:11=unchecked-annotation",
                          "escape@11:11#1=opaque:2", "escape@11:11#2=opaque:2",
                          "escape@12:13=unchecked-annotation",
                          "escape@12:13#1=opaque:2", "escape@12:13#2=opaque:2",
                          "escape@13:12=unchecked-annotation",
                          "escape@13:12#1=opaque:2", "escape@13:12#2=opaque:2",
                          "escape@14:9=exported:2", "escape@14:9#1=opaque:2",
                          "escape@14:9#2=opaque:2", "escape@15:10=exported:2",
                          "escape@15:10#1=opaque:2",
                          "escape@15:10#2=opaque:2"));
  EXPECT_THAT(unresolvedOf("calls"),
              testing::IsSupersetOf({"ext:escape@16:7=unchecked-annotation",
                                     "ext:escape@16:10=static-storage"}));
  EXPECT_THAT(trustsOf("calls"), ElementsAre("escape@11:11 S::field@4:15",
                                             "escape@12:13 S::field@4:15",
                                             "escape@13:12 calls::local@10:6",
                                             "escape@16:7 ext@8:6"));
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
  EXPECT_THAT(obligationsOf("dangling"), ElementsAre("escape@8:28"));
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
  // A class assigned is each of its pointers: what a by-value parameter
  // holds is up to the callers, opaquely.
  EXPECT_THAT(obligationsOf("copy"),
              ElementsAre("escape@4:23=opaque:0", "escape@4:23#1=opaque:0"));
  EXPECT_THAT(
      ofCategory(obligationsOf("build"), "escape"),
      ElementsAre("escape@5:24=static-storage", "escape@5:24#1=opaque:0"));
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
  // checked: the extractor exports it as for any parameter, and records how
  // the warning checking it fared; without the warning, the escape the
  // score itself sees still violates it.
  EXPECT_THAT(unresolvedOf("keep"),
              testing::Contains("ext:escape@4:51=exported:0"));
  EXPECT_THAT(annotationsOf("keep"), ElementsAre("noescape:0@4:42=disabled"));
  EXPECT_THAT(obligationsOf("store"), ElementsAre("escape@5:50=exported:0"));
  EXPECT_THAT(annotationsOf("store"), ElementsAre("noescape:0@5:43=violated"));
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
  EXPECT_THAT(annotationsOf("stores"), ElementsAre("noescape:0@4:44=fired"));
  EXPECT_THAT(annotationsOf("passes"), ElementsAre("noescape:0@5:44=checked"));
  EXPECT_THAT(annotationsOf("ignored"),
              ElementsAre("noescape:0@8:45=disabled"));
  EXPECT_THAT(annotationsOf("several"), ElementsAre("noescape:1@10:53=checked",
                                                    "noescape:2@11:45=fired"));
  EXPECT_THAT(annotationsOf("tmpl"), ElementsAre("noescape:0@12:59=fired"));
  EXPECT_THAT(annotationsOf("unused"), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, NoEscapeTheScoreSeesViolated) {
  extract(R"cpp(
# 1 "system.h" 3
namespace std {
template <class T> struct vector { void push_back(const T &); T *p; };
}
# 6 "input.cc"
int *g;
int *ext(int *);
struct S { int *m; };
std::vector<int *> gv;
void out(__attribute__((noescape)) int *p, int **o) { *o = p; }
void heap(__attribute__((noescape)) int *p) { new S{p}; }
void push(__attribute__((noescape)) int *p) { gv.push_back(p); }
void inner(__attribute__((noescape)) int **pp) { g = *pp; }
void fresh(__attribute__((noescape)) int *p) { int **o = new int *; *o = p; }
void ignored(__attribute__((noescape)) int *p) { g = p; }
void indirect(__attribute__((noescape)) int *p, void (*f)(int *)) { f(p); }
void forwards(__attribute__((noescape)) int *p) { ext(p); }
)cpp",
          {"-std=c++20", "-Wlifetime-safety-noescape"});
  // The warning only sees a parameter escape through a return, into a
  // field, a global or the object. Any other escape the score itself is sure
  // of (a store through a pointer, into what `new` allocates, into a system
  // container, of what the parameter points to) makes the annotation
  // violated, whatever the warning says. What a callee that is not known may
  // do with its arguments is left to the promise.
  EXPECT_THAT(annotationsOf("out"), ElementsAre("noescape:0@11:41=violated"));
  EXPECT_THAT(annotationsOf("heap"), ElementsAre("noescape:0@12:42=violated"));
  EXPECT_THAT(annotationsOf("push"), ElementsAre("noescape:0@13:42=violated"));
  EXPECT_THAT(annotationsOf("inner"), ElementsAre("noescape:0@14:44=violated"));
  EXPECT_THAT(annotationsOf("fresh"), ElementsAre("noescape:0@15:43=violated"));
  EXPECT_THAT(annotationsOf("indirect"),
              ElementsAre("noescape:0@17:46=checked"));
  EXPECT_THAT(annotationsOf("forwards"),
              ElementsAre("noescape:0@18:46=checked"));
}

TEST_F(UnsafetyScoreExtractorTest, RenamedCalleesAreNotTrusted) {
  extract(R"cpp(
void labeled(__attribute__((noescape)) int *) __asm__("_esc2");
int *_Nonnull labeledResult() __asm__("_mk2");
void plain(__attribute__((noescape)) int *);
extern void (*fp)(__attribute__((noescape)) int *);
int calls(int *q) {
  labeled(q);
  plain(q);
  fp(q);
  return *labeledResult();
}
)cpp");
  // A declaration naming another symbol may reach a definition of the link
  // unit under another name, which the whole-program step does not match
  // with it: its annotations are not trusted.
  EXPECT_THAT(unresolvedOf("calls"),
              testing::IsSupersetOf({"labeled:escape@7:11=exported:0",
                                     "plain:escape@8:9=unchecked-annotation",
                                     "labeledResult:null@10:11"}));
  EXPECT_THAT(trustsOf("calls"),
              ElementsAre("escape@9:6 fp@5:15", "escape@8:9 plain@4:6"));
  // The summary tells functions from what holds a pointer called.
  const UnsafetyScoreEntitySummary *S = summaryOf(declNamed("calls"));
  ASSERT_TRUE(S);
  std::vector<std::string> Trusted;
  for (const TrustedDeclaration &D : S->TrustedDeclarations)
    Trusted.push_back(D.Name + (D.Holder ? " holder" : ""));
  EXPECT_THAT(Trusted, testing::UnorderedElementsAre("plain", "fp holder"));
}

TEST_F(UnsafetyScoreExtractorTest, NonNullResultsOfFunctionsNotDefinedHere) {
  extract(R"cpp(
int *_Nonnull declared();
int *attributed() __attribute__((returns_nonnull));
int *_Nonnull defined() { static int x; return &x; }
int *nullable();
int use() { return *declared() + *attributed() + *defined() + *nullable(); }
)cpp");
  // Nothing in the translation unit converts what a function it does not
  // define returns: if the link unit does not define it either, its call has
  // one Null obligation, as a conversion, which trusts the declaration (an
  // annotation outside the link unit). The dereferences trust the
  // declarations.
  EXPECT_THAT(unresolvedOf("use"),
              ElementsAre("declared:null@6:21=unchecked-annotation",
                          "attributed:null@6:35=unchecked-annotation"));
  EXPECT_THAT(trustsOf("use"), ElementsAre("null@6:21 declared@2:15",
                                           "null@6:35 attributed@3:6"));
  EXPECT_THAT(ofCategory(obligationsOf("use"), "null"),
              ElementsAre("null@6:20=declared-non-null",
                          "null@6:34=declared-non-null",
                          "null@6:50=declared-non-null", "null@6:63"));
}

TEST_F(UnsafetyScoreExtractorTest, NonNullResultsOfIndirectCalls) {
  extract(R"cpp(
int *_Nonnull (*fp)();
int *(*nullable)();
int *_Nonnull (*fps[1])();
int use() { return *fp() + *nullable() + *fps[0](); }
)cpp");
  // No return converts to what the type of an indirect callee declares: the
  // call has a Null obligation, which trusts the declaration of what holds
  // the pointer if the call names it (its dereference trusts the type).
  EXPECT_THAT(
      ofCategory(obligationsOf("use"), "null"),
      ElementsAre("null@5:21=unchecked-annotation", "null@5:28", "null@5:43"));
  EXPECT_THAT(trustsOf("use"), ElementsAre("null@5:21 fp@2:17"));
}

TEST_F(UnsafetyScoreExtractorTest, NoEscapeOfLargeFunctionsIsNotAnalyzed) {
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
  // The analysis skips a function whose CFG is larger than its budget.
  EXPECT_THAT(annotationsOf("big"),
              ElementsAre("noescape:0@4:41=not-analyzed"));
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
  // What a container, an atomic, a swapped or exchanged object of static
  // storage duration is given escapes; a lookup stores nothing.
  EXPECT_THAT(ofCategory(obligationsOf("stores"), "escape"),
              ElementsAre("escape@29:30", "escape@29:58", "escape@29:79"));
  EXPECT_THAT(ofCategory(obligationsOf("lookup"), "escape"), IsEmpty());
  EXPECT_THAT(ofCategory(obligationsOf("local"), "escape"), IsEmpty());
  EXPECT_THAT(obligationsOf("S::add"), ElementsAre("escape@28:65=into:this"));
  EXPECT_THAT(ofCategory(obligationsOf("swaps"), "escape"),
              ElementsAre("escape@32:49", "escape@32:70"));
  // A copy of a buffer or a range into storage of static storage duration
  // stores the pointers the source holds.
  EXPECT_THAT(ofCategory(obligationsOf("copies"), "escape"),
              ElementsAre("escape@33:48", "escape@33:73"));
  EXPECT_THAT(ofCategory(obligationsOf("ownCopies"), "escape"), IsEmpty());
  // A stream holds nothing it prints.
  EXPECT_THAT(ofCategory(obligationsOf("print"), "escape"), IsEmpty());
  // A block a system function may call once it returns escapes, with what
  // it captures; one it declares `noescape` does not. (`dispatch` has no
  // definition here, so that the link unit may have one: the escape is
  // charged if it does not.)
  EXPECT_THAT(ofCategory(obligationsOf("blocks"), "escape"), IsEmpty());
  EXPECT_THAT(unresolvedOf("blocks"), ElementsAre("dispatch:escape@36:50"));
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
              ElementsAre("escape@4:13=static-storage",
                          "escape@4:13#1=static-storage"));
  EXPECT_THAT(obligationsOf("zero"), IsEmpty());
  EXPECT_THAT(
      obligationsOf("both"),
      ElementsAre("escape@6:3=static-storage", "escape@6:3#1=static-storage"));
  EXPECT_THAT(obligationsOf("none"), IsEmpty());
  EXPECT_THAT(obligationsOf("partial"), ElementsAre("escape@9:3"));
  EXPECT_THAT(obligationsOf("f"), ElementsAre("escape@10:27=opaque:0"));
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
  // A conversion to `void *` hides none of the three levels of an `S *`; an
  // integer a pointer is converted to still holds it.
  EXPECT_THAT(obligationsOf("erased"),
              ElementsAre("escape@9:20", "escape@9:20#1", "escape@9:20#2"));
  EXPECT_THAT(ofCategory(obligationsOf("passed"), "escape"),
              ElementsAre("escape@10:26", "escape@10:26#1", "escape@10:26#2"));
  EXPECT_THAT(obligationsOf("laundered"), ElementsAre("escape@11:23"));
}

TEST_F(UnsafetyScoreExtractorTest, IndirectionLevelsCountPointersNotNesting) {
  extract(R"cpp(
struct L0 { int x; };
struct L1 { L0 a, b, c; };
struct L2 { L1 a, b, c; };
struct L3 { L2 a, b, c; };
struct L4 { L3 a, b, c; };
struct L5 { L4 a, b, c; };
struct L6 { L5 a, b, c; };
struct L7 { L6 a, b, c; };
struct L8 { L7 a, b, c; };
struct L9 { L8 a, b, c; };
template <class T> struct Box { T *p; };
template <class T> struct Plain { T v; };
extern void (*deep)(L9 *);
extern void (*box)(Box<int> *);
extern void (*plain)(Plain<int> *);
void f(L9 *d, Box<int> *b, Plain<int> *p) { deep(d); box(b); plain(p); }
)cpp");
  // Classes held by value add no level, however deep they nest. A
  // specialization not instantiated counts the pointers its template
  // declares.
  std::vector<std::string> O = ofCategory(obligationsOf("f"), "escape");
  EXPECT_THAT(
      O, ElementsAre("escape@17:50=exported:0", "escape@17:58=exported:1",
                     "escape@17:58#1=opaque:1", "escape@17:68=exported:2"));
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
  // duration, or on the heap, does not.
  EXPECT_THAT(callsOf("local"),
              ElementsAre("constructor:R::R@10:26 0:forwards=0 this:own",
                          "operator:R::operator=@10:31 0:forwards=0 this:own"));
  EXPECT_THAT(callsOf("stored"),
              ElementsAre("constructor:R::R@11:34 0:forwards=0",
                          "operator:R::operator=@11:44 0:forwards=0",
                          "constructor:R::R@11:60 0:forwards=0"));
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
)cpp");
  // The frame keeps each parameter holding a pointer (its escape is up to
  // the callers), and `this`.
  EXPECT_THAT(obligationsOf("co"), ElementsAre("escape@28:14=exported:0"));
  EXPECT_THAT(obligationsOf("C::m"), ElementsAre("escape@30:9"));
}

TEST_F(UnsafetyScoreExtractorTest, ReturnedClosuresCapturingLocals) {
  extract(R"cpp(
auto dangling() { int x = 0; return [&x] { return x; }; }
auto implicit() { int x = 0; return [&] { return x; }; }
auto referee(int &r) { return [&r] { return r; }; }
auto copied() { int x = 0; return [x] { return x; }; }
)cpp");
  // A closure returned that refers to a local dangles.
  EXPECT_THAT(obligationsOf("dangling"), ElementsAre("escape@2:39"));
  EXPECT_THAT(obligationsOf("implicit"), ElementsAre("escape@3:38"));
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
  // One level per pointer a block copies, and per variable it shares.
  EXPECT_THAT(ofCategory(obligationsOf("copies"), "escape"),
              ElementsAre("escape@4:40"));
  EXPECT_THAT(ofCategory(obligationsOf("shares"), "escape"),
              ElementsAre("escape@5:39"));
  EXPECT_THAT(obligationsOf("nothing"), IsEmpty());
}

TEST_F(UnsafetyScoreExtractorTest, IndirectArgumentsOfStaticStorage) {
  extract(R"cpp(
struct S { int *a; };
S gs;
extern void (*fp)(S *);
void f() { fp(&gs); fp(nullptr); }
)cpp");
  // An object of static storage duration is alive and outlives anything;
  // what it holds may not be. Null passes nothing.
  std::vector<std::string> O = obligationsOf("f");
  EXPECT_THAT(lifetimes(O),
              ElementsAre("lifetime@5:15=static-storage", "lifetime@5:15#1"));
  EXPECT_THAT(ofCategory(O, "escape"),
              ElementsAre("escape@5:15=static-storage", "escape@5:15#1"));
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
  // What a callee the translation unit does not define may do with its
  // arguments is recorded with the call, as an indirect call charges it,
  // for the whole-program step to charge if the link unit does not define
  // it either: a parameter's (exported), the object a reference designates
  // (only its escape), a `noescape` parameter's (whose escape the
  // annotation decides, trusted unchecked: the call is only charged if no
  // definition is in the link unit), the address of a global
  // (alive and outliving anything), the object of a member function (only
  // its escape). Nothing for a callee defined here, nor for a system one.
  EXPECT_THAT(
      unresolvedOf("calls"),
      ElementsAre(
          "declared:lifetime@12:12=exported:0",
          "declared:bounds@12:12=exported:0",
          "declared:escape@12:12=exported:0", "declared:lifetime@12:15=opaque",
          "declared:bounds@12:15=opaque", "declared:escape@12:15",
          "declared:escape@12:15#1=opaque", "declared:lifetime@12:22",
          "declared:bounds@12:22", "declared:escape@12:22=unchecked-annotation",
          "declared:lifetime@13:12=static-storage", "declared:bounds@13:12",
          "declared:escape@13:12=static-storage", "declared:lifetime@13:16",
          "declared:bounds@13:16", "declared:escape@13:16",
          "declared:escape@13:16#1", "O::m:escape@16:3=exported:1",
          "O::m:lifetime@16:7", "O::m:bounds@16:7", "O::m:escape@16:7",
          "O::v:escape@17:3=exported:2"));
  EXPECT_THAT(callsOf("calls"), testing::Contains("direct:defined@14:3"));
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
  // What a container constructs its element from escapes if the element may
  // hold pointers: a derived pointer, a closure, an lvalue kept by
  // reference, the members of an aggregate; and the elements of a range.
  EXPECT_THAT(ofCategory(obligationsOf("derived"), "escape"),
              ElementsAre("escape@26:42"));
  EXPECT_THAT(ofCategory(obligationsOf("lambda"), "escape"),
              ElementsAre("escape@27:41"));
  EXPECT_THAT(ofCategory(obligationsOf("ref"), "escape"),
              ElementsAre("escape@28:38"));
  EXPECT_THAT(ofCategory(obligationsOf("aggregate"), "escape"),
              ElementsAre("escape@29:44", "escape@29:48"));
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

TEST_F(UnsafetyScoreExtractorTest, AlgorithmsStoreIntoTheirOutputs) {
  extract(R"cpp(
# 1 "system.h" 3
namespace std {
template <class _InputIterator, class _OutputIterator, class _Predicate>
_OutputIterator copy_if(_InputIterator, _InputIterator, _OutputIterator,
                        _Predicate);
template <class _ForwardIterator, class _Tp>
void replace(_ForwardIterator, _ForwardIterator, const _Tp &, const _Tp &);
template <class _ForwardIterator, class _Generator>
void generate(_ForwardIterator, _ForwardIterator, _Generator);
template <class _ForwardIterator, class _Tp>
void iota(_ForwardIterator, _ForwardIterator, _Tp);
template <class _RandomAccessIterator>
void sort(_RandomAccessIterator, _RandomAccessIterator);
template <class _InputIterator, class _Tp>
_InputIterator find(_InputIterator, _InputIterator, const _Tp &);
template <class _InputIterator, class _Function>
_Function for_each(_InputIterator, _InputIterator, _Function);
} // namespace std
# 20 "input.cc"
int *garr[4];
void copyIf() { int x; int *a[1] = {&x}; std::copy_if(a, a + 1, garr, [](int *) { return true; }); }
void useReplace() { int x; std::replace(garr, garr + 4, (int *)nullptr, &x); }
void useGenerate() { int x; std::generate(garr, garr + 4, [&x] { return &x; }); }
void useIota() { int x; std::iota(garr, garr + 1, &x); }
void useSort() { std::sort(garr, garr + 4); }
void useFind() { int x; std::find(garr, garr + 4, &x); }
void forEach() { int x; std::for_each(garr, garr + 4, [&x](int *) { ++x; }); }
void local() { int x; int *a[1] = {&x}; int *b[1]; std::copy_if(a, a + 1, b, [](int *) { return true; }); }
)cpp");
  // An algorithm stores in the elements of its outputs the elements of its
  // inputs, the values it is given, and what a callable it calls returns; a
  // range is not its own destination; lookups store nothing.
  EXPECT_THAT(ofCategory(obligationsOf("copyIf"), "escape"),
              ElementsAre("escape@22:55"));
  EXPECT_THAT(ofCategory(obligationsOf("useReplace"), "escape"),
              ElementsAre("escape@23:73"));
  EXPECT_THAT(ofCategory(obligationsOf("useGenerate"), "escape"),
              ElementsAre("escape@24:59"));
  EXPECT_THAT(ofCategory(obligationsOf("useIota"), "escape"),
              ElementsAre("escape@25:51"));
  for (const char *Fn : {"useSort", "useFind", "forEach", "local"})
    EXPECT_THAT(ofCategory(obligationsOf(Fn), "escape"), IsEmpty()) << Fn;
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
  // The elements of a view are elsewhere; storing in an object holding
  // references stores through them; rebinding a view stores nothing.
  EXPECT_THAT(ofCategory(obligationsOf("viaSpan"), "escape"),
              ElementsAre("escape@22:84"));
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
  // A closure capturing a local by reference dangles once returned, through
  // a variable, a wrapper or an aggregate; not what a call of it computes.
  EXPECT_THAT(obligationsOf("local"), ElementsAre("escape@12:38"));
  EXPECT_THAT(obligationsOf("wrapped"), ElementsAre("escape@13:74"));
  EXPECT_THAT(obligationsOf("assigned"), ElementsAre("escape@14:78"));
  EXPECT_THAT(obligationsOf("aggregate"), ElementsAre("escape@15:39"));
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
  // Only what the function keeps, or gives another thread, escapes: not the
  // thread handle it writes, nor the function it runs. The functions have
  // no definition here, so that the link unit may have one: what escapes is
  // charged if it does not.
  for (StringRef Caller : {"async", "buffer", "specific", "thread"})
    EXPECT_THAT(ofCategory(obligationsOf(Caller), "escape"), IsEmpty());
  EXPECT_THAT(unresolvedOf("async"),
              ElementsAre("dispatch_async_f:escape@17:61"));
  EXPECT_THAT(unresolvedOf("buffer"), ElementsAre("setvbuf:escape@18:47"));
  EXPECT_THAT(unresolvedOf("specific"),
              ElementsAre("pthread_setspecific:escape@19:64"));
  EXPECT_THAT(unresolvedOf("thread"),
              ElementsAre("pthread_create:escape@20:70"));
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
  // initialized (here, with nothing).
  EXPECT_THAT(unresolvedOf("construct"), ElementsAre("N::N:escape@5:22"));
  EXPECT_THAT(obligationsOf("allocate"), ElementsAre("escape@6:22"));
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
      Names[U.ReadableName] = U.Internal ? "internal" : "external";
  }
  // A function of a type of the translation unit is local to it; the type
  // a conversion function converts to is not part of its name.
  EXPECT_EQ(Names, (std::map<std::string, std::string>{
                       {"WTF::f", "internal"},
                       {"WTF::RefPtr::operator (conversion)", "external"},
                       {"use", "external"}}));
}

TEST_F(UnsafetyScoreExtractorTest, SanitizerGapsDoNotTrap) {
  compiled();
  extract(R"cpp(
struct S { int m; static int sm; void f(); };
void parenthesized(int i) {
  int arr[4] = {};
  (arr[i]) = 1;
  int x = (arr[i]);
  arr[i]++;
  ++arr[i];
  --arr[i];
}
void members(S *p, int i) {
  S a[4];
  a[i].f();
  (void)a[i].sm;
  (void)(*p).sm;
  (*p).f();
  (*p).~S();
}
void increments(int *p) {
  (*p)++;
  --(*p);
}
)cpp",
          {"-std=c++20", "-fsanitize=null,array-bounds"});
  // Code generation allows one past the end of a parenthesized subscript and
  // of the operand of `++` and `--`, which it does not null-check either; it
  // checks neither the base of a method call nor that of a static member.
  for (const char *Name : {"parenthesized", "members", "increments"})
    for (const std::string &O : obligationsOf(Name))
      EXPECT_THAT(O, testing::Not(testing::HasSubstr("sanitizer"))) << Name;
}

TEST_F(UnsafetyScoreExtractorTest, NullSanitizerIsDroppedInCoroutines) {
  compiled();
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
  *p = 1;
  co_return 0;
}
int function(int *p) { return *p; }
)cpp",
          {"-std=c++20", "-fsanitize=null"});
  EXPECT_EQ(countOf(obligationsOf("co"), "null"), 1u);
  for (const std::string &O : obligationsOf("co"))
    EXPECT_THAT(O, testing::Not(testing::HasSubstr("sanitizer")));
  EXPECT_THAT(obligationsOf("function"),
              testing::Contains("null@32:31=sanitizer"));
}

TEST_F(UnsafetyScoreExtractorTest, TrapvOnlyWhereEmitted) {
  compiled();
  extract(R"cpp(
int h(int x = __INT_MAX__ + 0);
int defaults(int i) { return h(); }
int lambdas(int i) { return [i] { return i + 1; }(); }
)cpp",
          {"-std=c++20", "-ftrapv"});
  // A default argument is emitted by each caller, which may be compiled
  // without -ftrapv; the numbered name of a lambda only matters to the
  // ignorelist, which -ftrapv does not consult.
  EXPECT_THAT(obligationsOf("h"), ElementsAre("overflow@2:27"));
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

TEST_F(UnsafetyScoreExtractorTest, WebKitGuardiansReachedOtherwise) {
  extract(std::string(WebKitMocks) + R"cpp(
int capturedByReference() {
  RefPtr<Node> g = getNode();
  auto kill = [&g] { g = RefPtr<Node>(nullptr); };
  {
    Node *p = g.get();
    kill();
    return p->x;
  }
}
int aliasedByAssignment() {
  RefPtr<Node> g = getNode();
  RefPtr<Node> *gp = &(g = g);
  {
    Node *p = g.get();
    *gp = RefPtr<Node>(nullptr);
    return p->x;
  }
}
int rawAliasedByAssignment() {
  RefPtr<Node> g = getNode();
  {
    Node *p = g.get();
    Node *&r = (p = g.get());
    r = getNode();
    return p->x;
  }
}
)cpp");
  // A lambda, or what the result of an assignment is bound to, may change
  // the variables behind the checker's back.
  for (const char *Name :
       {"capturedByReference", "aliasedByAssignment", "rawAliasedByAssignment"})
    for (const std::string &O : obligationsOf(Name))
      EXPECT_THAT(O, testing::Not(testing::HasSubstr("webkit"))) << Name;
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
  // obligation of the argument, charged to the caller.
  EXPECT_THAT(lifetimes(obligationsOf("viaVariable")),
              ElementsAre(testing::HasSubstr("if:webkit-ref-counted")));
  for (const char *Name : {"viaCall", "viaElement", "viaConditional"})
    for (const std::string &O : obligationsOf(Name))
      EXPECT_THAT(O, testing::Not(testing::HasSubstr("webkit"))) << Name;
}

TEST_F(UnsafetyScoreExtractorTest, WebKitSuppressionsWithSeveralAttributes) {
  extract(std::string(WebKitMocks) + R"cpp(
[[clang::suppress("type")]] [[clang::suppress]] void both() {
  getNode()->update();
}
)cpp");
  EXPECT_THAT(withoutLocations(obligationsOf("both")),
              ElementsAre("null", "lifetime?suppressed-if:webkit-ref-counted"));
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
                  // `other->`, not what `other` points to.
                  "null@15:37 Box", "lifetime@15:37 Box"));
  // Indexing and arithmetic compute what may leave what the class owns.
  EXPECT_THAT(
      obligationsOf("Box::index"),
      UnorderedElementsAre("bounds@12:32", "null@12:32", "lifetime@12:32"));
  EXPECT_THAT(
      obligationsOf("Box::offset"),
      UnorderedElementsAre("bounds@13:29", "null@13:25", "lifetime@13:25"));
  // The class says nothing about other objects, locals, lambdas,
  // constructors and destructors.
  EXPECT_THAT(obligationsOf("Box::ofOther"),
              UnorderedElementsAre("null@14:38", "lifetime@14:38=opaque:0"));
  EXPECT_THAT(obligationsOf("Box::ofOtherField"),
              UnorderedElementsAre("null@15:31", "lifetime@15:31",
                                   "null@15:37=owner-invariant",
                                   "lifetime@15:37=owner-invariant"));
  EXPECT_THAT(withoutLocations(obligationsOf("Box::local")),
              UnorderedElementsAre("null", "lifetime"));
  // (The constructor also stores `q` in the object, an escape.)
  EXPECT_THAT(withoutLocations(obligationsOf("Box::Box")),
              UnorderedElementsAre("null", "lifetime", "escape=into:this"));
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
  // Not the fields of a base, nor classes that do not say they own them.
  EXPECT_THAT(ownerInvariantObligations(),
              UnorderedElementsAre(
                  "null@12:22 SelfContained", "lifetime@12:22 SelfContained",
                  "null@20:20 Holder<int>", "lifetime@20:20 Holder<int>",
                  "null@20:20 Holder<long>", "lifetime@20:20 Holder<long>",
                  "null@25:20 SwiftHolder<int>",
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
              UnorderedElementsAre("null@5:36", "lifetime@5:36"));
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

TEST_F(UnsafetyScoreExtractorTest, OwnerInvariantNotForFieldsMadeNull) {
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
  // Wherever the function makes a field null, the class is not trusted for
  // it there, whether it is a raw pointer (neither for Null nor Lifetime)
  // or a smart pointer.
  for (StringRef F :
       {"Box::reset", "Box::resetNull", "Box::release", "Box::assignNull",
        "Box::assignEmpty", "Box::moved", "Box::exchanged", "Box::swapped",
        "Box::swappedInto", "Box::before", "Box::inLambda", "Box::deleted",
        "Box::deletedGet", "Box::assignedNull", "Box::assignedZero",
        "Box::freed", "Box::destroyed"}) {
    std::vector<std::string> Obligations = obligationsOf(F);
    EXPECT_THAT(Obligations, testing::Contains(testing::StartsWith("null")))
        << F;
    for (const std::string &O : Obligations)
      EXPECT_THAT(O, testing::Not(testing::HasSubstr("owner-invariant"))) << F;
  }
  // Other fields are still trusted.
  EXPECT_THAT(obligationsOf("Box::other"),
              testing::Contains(testing::EndsWith("=owner-invariant")));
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
}

TEST_F(UnsafetyScoreExtractorTest,
       FunctionsSystemCodeDeclaresAndTheProjectDefines) {
  // `/sys/lib.h` declares `libfn`, which the project defines: it is the
  // project's at every call, before its definition as after. `Holder::set`
  // it declares and this translation unit does not define may be defined by
  // the link unit: its call is recorded as any, and what the model of the
  // library charges at it (storing `p` in a global) only if the link unit
  // does not define it.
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
  EXPECT_THAT(unresolvedOf("keep"),
              ElementsAre("Holder::set:escape@7:27=exported:0"));
}

} // namespace
