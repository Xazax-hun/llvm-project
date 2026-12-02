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
#include "clang/ScalableStaticAnalysis/Core/TUSummary/ExtractorRegistry.h"
#include "clang/ScalableStaticAnalysis/Core/TUSummary/TUSummary.h"
#include "clang/ScalableStaticAnalysis/Core/TUSummary/TUSummaryBuilder.h"
#include "clang/Tooling/Tooling.h"
#include "llvm/Support/FormatVariadic.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include <map>

using namespace clang;
using namespace ssaf;
using testing::ElementsAre;
using testing::IsEmpty;
using testing::UnorderedElementsAre;

namespace {

AST_MATCHER(FunctionDecl, isPrimaryTemplate) {
  return Node.getDescribedFunctionTemplate() != nullptr;
}

struct UnsafetyScoreExtractorTest : TestFixture {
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

  void extract(StringRef Code, std::vector<std::string> Args = {"-std=c++20"}) {
    AST = tooling::buildASTFromCodeWithArgs(Code, Args);
    ASSERT_TRUE(AST);
    if (WithPreprocessor)
      Builder.setPreprocessor(&AST->getPreprocessor());
    auto Extractor =
        makeTUSummaryExtractor(UnsafetyScoreEntitySummary::Name.str(), Builder);
    ASSERT_TRUE(Extractor);
    Extractor->HandleTranslationUnit(AST->getASTContext());
  }

  /// \returns the obligations of the non-template entity named \p Name as
  /// "category@line:column", followed by "#ordinal" when it is not zero, by
  /// "=mechanism" when the obligation is discharged, and by "?if:mechanism"
  /// or "?suppressed-if:mechanism" for each conditional mechanism.
  std::vector<std::string> obligationsOf(StringRef Name) {
    using namespace ast_matchers;
    auto Matches =
        match(namedDecl(hasName(Name),
                        unless(anyOf(isImplicit(), functionTemplateDecl(),
                                     functionDecl(isPrimaryTemplate()))))
                  .bind("d"),
              AST->getASTContext());
    if (Matches.empty()) {
      ADD_FAILURE() << "no declaration named " << Name.str();
      return {};
    }
    const auto *D = Matches[0].getNodeAs<NamedDecl>("d");
    return obligationsOf(D);
  }

  /// \returns the obligations of \p D as obligationsOf(StringRef) does.
  std::vector<std::string> obligationsOf(const NamedDecl *D) {
    std::optional<EntityName> EN = getEntityName(D);
    if (!EN) {
      ADD_FAILURE() << "no entity name for " << D->getNameAsString();
      return {};
    }
    std::vector<std::string> Result;
    auto &Entities = getEntities(getIdTable(Summary));
    auto IdIt = Entities.find(*EN);
    if (IdIt == Entities.end())
      return Result;
    auto &Data = getData(Summary)[UnsafetyScoreEntitySummary::summaryName()];
    auto It = Data.find(IdIt->second);
    if (It == Data.end())
      return Result;
    const auto &S =
        static_cast<const UnsafetyScoreEntitySummary &>(*It->second);
    for (const Obligation &O : S.Obligations) {
      std::string Str =
          llvm::formatv("{0}@{1}:{2}", toString(O.Category), O.Line, O.Column);
      if (O.Ordinal)
        Str += "#" + std::to_string(O.Ordinal);
      if (O.By != Mechanism::None)
        Str += "=" + toString(O.By).str();
      for (const ConditionalVerdict &C : O.Conditional)
        Str +=
            (C.Suppressed ? "?suppressed-if:" : "?if:") + toString(C.By).str();
      Result.push_back(Str);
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
              UnorderedElementsAre("null@3:10", "lifetime@3:10"));
}

TEST_F(UnsafetyScoreExtractorTest, DereferencesPlusOverflow) {
  extract(R"cpp(
int sum(int *p, int *d) {
  return *p + *d;
}
)cpp");
  EXPECT_THAT(obligationsOf("sum"),
              UnorderedElementsAre("null@3:10", "lifetime@3:10", "null@3:15",
                                   "lifetime@3:15", "overflow@3:13"));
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
              UnorderedElementsAre("null@7:11", "lifetime@7:11"));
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
  EXPECT_THAT(
      obligationsOf("pointer"),
      UnorderedElementsAre("bounds@3:13", "null@3:13", "lifetime@3:13"));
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
              UnorderedElementsAre("bounds@3:9", "bounds@4:3", "bounds@5:5",
                                   "bounds@6:12"));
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
  EXPECT_THAT(obligationsOf("casts"),
              UnorderedElementsAre("cast@5:9", "cast@6:9", "cast@7:9",
                                   "cast@8:9", "cast@9:9", "cast@16:9",
                                   "null@16:26", "lifetime@16:26"));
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
  EXPECT_THAT(
      obligationsOf("quals"),
      UnorderedElementsAre("cast@6:9", "cast@7:9", "cast@8:9", "cast@9:9"));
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
  // of one expansion share a location and are told apart by ordinal. The
  // second dereference of a pointer cannot be the first to find it null.
  EXPECT_THAT(obligationsOf("macro"),
              UnorderedElementsAre(
                  "null@4:10", "lifetime@4:10", "null@4:10#1=known-non-null",
                  "lifetime@4:10#1", "null@5:10", "lifetime@5:10",
                  "null@5:10#1=known-non-null", "lifetime@5:10#1"));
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
              UnorderedElementsAre("null@5:7", "lifetime@5:7"));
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
              UnorderedElementsAre("null@3:17", "lifetime@3:17"));
  EXPECT_THAT(obligationsOf("operator()"),
              UnorderedElementsAre("null@3:47", "lifetime@3:47"));
}

TEST_F(UnsafetyScoreExtractorTest, TemplateInstantiations) {
  extract(R"cpp(
template <typename T> T get(T *p) { return *p; }
int use(int *p) { return get(p); }
)cpp");
  // The primary template is skipped; the instantiation is summarized.
  EXPECT_THAT(obligationsOf("get"),
              UnorderedElementsAre("null@2:44", "lifetime@2:44"));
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
              UnorderedElementsAre("null@4:11", "lifetime@4:11", "null@4:11#1",
                                   "null@4:24", "overflow@4:20"));
}

TEST_F(UnsafetyScoreExtractorTest, OverloadedArrowAndStaticMembers) {
  extract(R"cpp(
struct T { int m; static int s; };
struct Ptr { T *operator->(); };
int arrow(Ptr p, T *t) {
  return p->m + t->s;
}
)cpp");
  // The overloaded `->` is accounted for by `Ptr`, and naming a static member
  // through a pointer does not access the object.
  EXPECT_THAT(obligationsOf("arrow"), ElementsAre("overflow@5:15"));
}

TEST_F(UnsafetyScoreExtractorTest, GenericLambda) {
  extract(R"cpp(
int generic(int *p) {
  auto g = [](auto *q) { return *q; };
  return g(p);
}
)cpp");
  EXPECT_THAT(obligationsOf("operator()"),
              UnorderedElementsAre("null@3:33", "lifetime@3:33"));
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
  // same location are told apart by ordinal.
  EXPECT_THAT(obligationsOf("twice"),
              UnorderedElementsAre("overflow@1:1", "overflow@1:1#1"));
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
                  "overflow@7:7", "null@7:11=known-non-null", "lifetime@7:11",
                  "null@8:24=known-non-null", "lifetime@8:24", "overflow@9:7",
                  "overflow@12:5", "null@12:9=known-non-null", "lifetime@12:9",
                  "overflow@15:5", "null@15:13=known-non-null",
                  "lifetime@15:13", "null@15:20=known-non-null",
                  "lifetime@15:20"));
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
                                   "lifetime@12:12", "null@14:15",
                                   "lifetime@14:15", "null@14:24",
                                   "lifetime@14:24"));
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
              UnorderedElementsAre("null@6:18=known-non-null", "lifetime@6:18",
                                   "null@7:10=known-non-null", "lifetime@7:10",
                                   "null@9:29=known-non-null", "lifetime@9:29",
                                   "null@10:18=known-non-null",
                                   "lifetime@10:18"));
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
                  "null@9:13=known-non-null", "lifetime@9:13", "overflow@9:17",
                  "null@9:21=known-non-null", "lifetime@9:21", "null@9:21#1",
                  "bounds@12:12", "null@12:12=known-non-null", "lifetime@12:12",
                  "null@14:10=known-non-null", "lifetime@14:10"));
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
  if (!st)
    abort();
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
  EXPECT_THAT(
      obligationsOf("c"),
      UnorderedElementsAre("bounds@4:16", "null@5:10", "lifetime@5:10"));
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
                  "null@6:11=sanitizer", "lifetime@6:11",
                  "overflow@6:14=sanitizer", "div-by-zero@6:18=sanitizer",
                  "overflow@6:18=sanitizer", "overflow@6:22=sanitizer",
                  "shift@6:27=sanitizer", "overflow@6:33=sanitizer",
                  "bounds@6:40=sanitizer", "overflow@6:42=sanitizer",
                  "conversion@6:48=sanitizer", "overflow@7:5=sanitizer",
                  "bounds@7:11", "null@7:11=known-non-null", "lifetime@7:11",
                  "cast@8:9", "overflow@9:12=sanitizer", "null@9:15=sanitizer",
                  "lifetime@9:15"));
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
  // is charged once. A string literal is null-terminated.
  EXPECT_THAT(
      obligationsOf("libc"),
      UnorderedElementsAre("bounds@10:3", "bounds@11:3", "bounds@12:3"));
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
  EXPECT_THAT(obligationsOf("attrs"),
              UnorderedElementsAre("bounds@11:3", "bounds@12:14"));
}

TEST_F(UnsafetyScoreExtractorTest, SafeBuffersKeysMatchTheBuiltinOperation) {
  extract(R"cpp(
struct Buf { [[clang::unsafe_buffer_usage]] int &operator[](int); };
template <typename T> int &get(T &t, int i) { return t[i]; }
int use(int *p, Buf &b, int i) { return get(p, i) + get(b, i); }
)cpp");
  // The annotated operator and the raw subscript are charged at the `]`.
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
  EXPECT_THAT(Bounds, ElementsAre(ElementsAre("bounds@3:57"),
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
  EXPECT_THAT(obligationsOf("raw"),
              UnorderedElementsAre("bounds@3:4", "bounds@4:13", "null@4:13",
                                   "lifetime@4:13", "bounds@4:21", "null@4:17",
                                   "lifetime@4:17", "overflow@4:15"));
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
void generic(char *d, const char *s) {
  auto g = [](char *x, auto y) { memcpy(x, y, 1); };
  g(d, s);
}
)cpp")
              .str());
  // FIXME: The analysis analyzes a lambda in a function only with the
  // function, which has the body of a generic lambda's template rather than
  // of its specializations, so the call to `memcpy` is not charged.
  EXPECT_THAT(obligationsOf("operator()"), IsEmpty());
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
  EXPECT_THAT(obligationsOf("optOut"),
              UnorderedElementsAre(
                  "bounds@5:3=safe-buffers-opt-out",
                  "bounds@6:6=safe-buffers-opt-out", "null@6:6", "lifetime@6:6",
                  "bounds@7:6", "null@7:6=known-non-null", "lifetime@7:6",
                  "bounds@9:6", "null@9:6=known-non-null", "lifetime@9:6"));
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
                                   "bounds@6:6", "null@6:6", "lifetime@6:6"));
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
  // Sema analyzes neither functions annotated [[clang::unsafe_buffer_usage]],
  // nor those where its warnings are ignored where they start, nor default
  // member initializers and global variables on their own.
  EXPECT_THAT(obligationsOf("annotated"), ElementsAre("bounds@11:3"));
  EXPECT_THAT(obligationsOf("operator()"), ElementsAre("bounds@12:9"));
  EXPECT_THAT(obligationsOf("ignoredAtStart"), ElementsAre("bounds@20:3"));
  EXPECT_THAT(obligationsOf("WithInit"), ElementsAre("bounds@25:13"));
  EXPECT_THAT(obligationsOf("global"), ElementsAre("bounds@27:16"));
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
#if defined(CHECKED)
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
  T &operator*() const { return *p_; }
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
  /// Extracts StdLibUse with the library configured by \p Define.
  std::vector<std::string> library(StringRef Define = "") {
    std::vector<std::string> Args = {"-std=c++20", "-I/sys"};
    if (!Define.empty())
      Args.push_back(("-D" + Define).str());
    AST = tooling::buildASTFromCodeWithArgs(
        StdLibUse, Args, "input.cc", "clang-tool",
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
    return obligationsOf("library");
  }
};

TEST_F(UnsafetyScoreLibraryTest, UncheckedLibrary) {
  // `at` throws instead. Only the constant index into `std::array` is known
  // to be within bounds.
  EXPECT_THAT(library(), UnorderedElementsAre(
                             "bounds@7:23", "bounds@8:13", "bounds@8:19",
                             "bounds@8:42", "bounds@8:49=constant-index",
                             "bounds@8:56", "precondition@8:61",
                             "precondition@8:70", "null@9:11", "null@9:20"));
}

TEST_F(UnsafetyScoreLibraryTest, CheckingLibraryTraps) {
  // Smart pointers check nothing, and a span built from a pointer cannot
  // check the extent it is given.
  EXPECT_THAT(library("CHECKED"),
              UnorderedElementsAre(
                  "bounds@7:23", "bounds@8:13=hardening",
                  "bounds@8:19=hardening", "bounds@8:42=hardening",
                  "bounds@8:49=constant-index", "bounds@8:56=hardening",
                  "precondition@8:61=hardening", "precondition@8:70=hardening",
                  "null@9:11", "null@9:20"));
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
  // preconditions; only the span built from an iterator is not.
  EXPECT_THAT(obligationsOf("views"),
              UnorderedElementsAre("bounds@5:23", "bounds@6:23", "bounds@7:20",
                                   "bounds@8:13"));
}

/// \returns the Lifetime obligations among \p Obligations.
std::vector<std::string>
lifetimes(const std::vector<std::string> &Obligations) {
  std::vector<std::string> Result;
  for (const std::string &O : Obligations)
    if (StringRef(O).starts_with("lifetime"))
      Result.push_back(O);
  return Result;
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
int throughCall() { int x = 0; int *p = pass(&x); return *p; }
int laundered() { int x = 0; int *p = (int *)(unsigned long)&x; return *p; }
int S::f() { int *q = &m; return *q; }
)cpp",
          LifetimeSafetyArgs);
  for (StringRef Name :
       {"param", "fromCall", "fromNew", "loaded", "element", "field", "global",
        "partial", "maybeUnset", "null", "captured", "throughCall", "laundered",
        "f", "operator()"})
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
  EXPECT_THAT(lifetimes(obligationsOf("operator()")),
              ElementsAre("lifetime@5:49=lifetime-safety", "lifetime@5:54"));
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
  // Parameters are protected by the callers.
  EXPECT_THAT(withoutLocations(obligationsOf("parameter")),
              ElementsAre("null", "lifetime"));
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
       {"unprotected", "unprotectedStore", "sameScope", "byParameter",
        "aliasedGuardian", "addressTaken", "rawParameter"})
    EXPECT_THAT(withoutLocations(obligationsOf(Name)),
                ElementsAre("null", "lifetime"))
        << Name;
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
  // parameter, which the callers protect.
  EXPECT_THAT(withoutLocations(obligationsOf("field")),
              ElementsAre("null", "lifetime"));
  EXPECT_THAT(withoutLocations(obligationsOf("trivialCall")),
              ElementsAre("null", "lifetime"));
  EXPECT_THAT(withoutLocations(obligationsOf("parameterCall")),
              ElementsAre("null", "lifetime"));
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

} // namespace
