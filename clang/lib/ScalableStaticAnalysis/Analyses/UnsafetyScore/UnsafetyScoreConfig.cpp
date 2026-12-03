//===- UnsafetyScoreConfig.cpp --------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The configuration of unsafety score reports; see UnsafetyScoreReport.h.
//
//===----------------------------------------------------------------------===//

#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScoreReport.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/SHA256.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/YAMLTraits.h"
#include <set>

using namespace clang;
using namespace ssaf;

namespace {

/// The configuration as written.
struct RawIndirect {
  std::optional<uint64_t> Base;
  /// No longer used (indirect calls charge the levels of their arguments as
  /// obligations); accepted so that older configurations still parse.
  std::optional<uint64_t> PerLevel;
};

struct RawWeights {
  std::optional<uint64_t> Default;
  std::map<std::string, uint64_t> Categories;
  std::optional<RawIndirect> IndirectCall;
};

struct RawComponent {
  std::string Name;
  std::vector<std::string> Paths;
};

struct RawExpectations {
  std::string File;
  std::string Prefix;
  bool Optional = false;
};

struct RawFamily {
  std::string Family;
  std::vector<std::string> ExcludedFiles;
  std::vector<RawExpectations> Expectations;
};

struct RawOpenApi {
  bool All = false;
  std::vector<std::string> Paths;
  std::vector<std::string> Functions;
};

struct RawEntry {
  std::string Name;
  std::optional<std::string> File;
  std::optional<std::string> USR;
  std::vector<std::string> Discharges;
  std::string Justification;
  std::string Owner;
};

struct RawConfig {
  unsigned Version = 0;
  std::optional<std::string> Root;
  std::optional<RawWeights> Weights;
  std::vector<RawComponent> Components;
  std::vector<RawFamily> Conditional;
  std::optional<RawOpenApi> OpenApi;
  std::vector<std::string> Exclude;
  std::vector<RawEntry> Allowlist;
};

constexpr unsigned SupportedVersion = 1;

/// The name allowlist entries use for indirect calls in `discharges`.
constexpr llvm::StringLiteral IndirectCallName = "indirect-call";

} // namespace

LLVM_YAML_IS_SEQUENCE_VECTOR(RawComponent)
LLVM_YAML_IS_SEQUENCE_VECTOR(RawExpectations)
LLVM_YAML_IS_SEQUENCE_VECTOR(RawFamily)
LLVM_YAML_IS_SEQUENCE_VECTOR(RawEntry)
LLVM_YAML_IS_STRING_MAP(uint64_t)

namespace llvm::yaml {

template <> struct MappingTraits<RawIndirect> {
  static void mapping(IO &IO, RawIndirect &R) {
    IO.mapOptional("base", R.Base);
    IO.mapOptional("per_level", R.PerLevel);
  }
};

template <> struct MappingTraits<RawWeights> {
  static void mapping(IO &IO, RawWeights &R) {
    IO.mapOptional("default", R.Default);
    IO.mapOptional("categories", R.Categories);
    IO.mapOptional("indirect_call", R.IndirectCall);
  }
  static std::string validate(IO &, RawWeights &R) {
    for (const auto &[Name, Weight] : R.Categories)
      if (!categoryFromString(Name))
        return "unknown obligation category '" + Name + "'";
    return "";
  }
};

template <> struct MappingTraits<RawComponent> {
  static void mapping(IO &IO, RawComponent &R) {
    IO.mapRequired("name", R.Name);
    IO.mapRequired("paths", R.Paths);
  }
  static std::string validate(IO &, RawComponent &R) {
    llvm::StringRef Name = R.Name;
    if (Name.empty() || Name.starts_with("/") || Name.ends_with("/") ||
        Name.contains("//") || Name.starts_with("("))
      return "a component needs a name of '/'-separated parts";
    if (R.Paths.empty())
      return "component '" + R.Name + "' needs at least one path";
    return "";
  }
};

template <> struct MappingTraits<RawExpectations> {
  static void mapping(IO &IO, RawExpectations &R) {
    IO.mapRequired("file", R.File);
    IO.mapOptional("prefix", R.Prefix);
    IO.mapOptional("optional", R.Optional);
  }
};

template <> struct MappingTraits<RawFamily> {
  static void mapping(IO &IO, RawFamily &R) {
    IO.mapRequired("family", R.Family);
    IO.mapOptional("excluded_files", R.ExcludedFiles);
    IO.mapOptional("expectations", R.Expectations);
  }
  static std::string validate(IO &, RawFamily &R) {
    std::optional<Mechanism> M = mechanismFromString(R.Family);
    if (!M || !isConditional(*M))
      return "unknown conditional mechanism family '" + R.Family + "'";
    return "";
  }
};

template <> struct MappingTraits<RawOpenApi> {
  static void mapping(IO &IO, RawOpenApi &R) {
    IO.mapOptional("all", R.All);
    IO.mapOptional("paths", R.Paths);
    IO.mapOptional("functions", R.Functions);
  }
};

template <> struct MappingTraits<RawEntry> {
  static void mapping(IO &IO, RawEntry &R) {
    IO.mapOptional("name", R.Name);
    IO.mapOptional("file", R.File);
    IO.mapOptional("usr", R.USR);
    IO.mapRequired("discharges", R.Discharges);
    IO.mapRequired("justification", R.Justification);
    IO.mapRequired("owner", R.Owner);
  }
  static std::string validate(IO &, RawEntry &R) {
    if (R.USR)
      return "allowlist entries cannot name a USR; use 'name' (and 'file' "
             "for an entity with internal linkage)";
    if (R.Name.empty())
      return "an allowlist entry needs a 'name'";
    if (llvm::StringRef(R.Justification).trim().empty())
      return "allowlist entry '" + R.Name + "' needs a 'justification'";
    if (llvm::StringRef(R.Owner).trim().empty())
      return "allowlist entry '" + R.Name + "' needs an 'owner'";
    if (R.Discharges.empty())
      return "allowlist entry '" + R.Name + "' discharges nothing";
    for (const std::string &D : R.Discharges)
      if (D != IndirectCallName && !categoryFromString(D))
        return "allowlist entry '" + R.Name + "' discharges '" + D +
               "', which is neither an obligation category nor '" +
               IndirectCallName.str() + "'";
    return "";
  }
};

template <> struct MappingTraits<RawConfig> {
  static void mapping(IO &IO, RawConfig &R) {
    IO.mapRequired("version", R.Version);
    IO.mapOptional("root", R.Root);
    IO.mapOptional("weights", R.Weights);
    IO.mapOptional("components", R.Components);
    IO.mapOptional("conditional", R.Conditional);
    IO.mapOptional("open_api", R.OpenApi);
    IO.mapOptional("exclude", R.Exclude);
    IO.mapOptional("allowlist", R.Allowlist);
  }
  static std::string validate(IO &, RawConfig &R) {
    if (R.Version != SupportedVersion)
      return "unsupported version " + std::to_string(R.Version) +
             " (expected " + std::to_string(SupportedVersion) + ")";
    return "";
  }
};

} // namespace llvm::yaml

//===----------------------------------------------------------------------===//
// Patterns
//===----------------------------------------------------------------------===//

llvm::Expected<ScorePattern> ScorePattern::create(llvm::StringRef Text,
                                                  Kind K) {
  if (Text.empty())
    return llvm::createStringError("invalid pattern: it is empty");
  ScorePattern P;
  P.Text = Text.str();
  P.Separator = K == Kind::Path ? '/' : ':';
  std::string Literal;
  bool Started = false;
  auto FlushLiteral = [&] {
    if (Literal.empty())
      return;
    if (!Started)
      P.Prefix = Literal;
    else
      P.Tokens.push_back({Token::Literal, Literal});
    Literal.clear();
  };
  for (size_t I = 0; I < Text.size(); ++I) {
    char C = Text[I];
    if (C == '\\') {
      if (I + 1 == Text.size())
        return llvm::createStringError(
            "invalid pattern '%s': it ends with '\\'", Text.str().c_str());
      Literal += Text[++I];
      continue;
    }
    if (C != '*' && C != '?') {
      Literal += C;
      continue;
    }
    FlushLiteral();
    Started = true;
    if (C == '?') {
      P.Tokens.push_back({Token::Question, ""});
    } else if (I + 1 < Text.size() && Text[I + 1] == '*') {
      ++I;
      P.Tokens.push_back({Token::DoubleStar, ""});
    } else {
      P.Tokens.push_back({Token::Star, ""});
    }
  }
  FlushLiteral();
  return P;
}

bool ScorePattern::match(llvm::StringRef S) const {
  if (!S.consume_front(Prefix))
    return false;
  if (Tokens.empty())
    return S.empty();
  // The positions of S the tokens so far may end at.
  size_t N = S.size();
  std::vector<char> Cur(N + 1, 0), Next(N + 1, 0);
  Cur[0] = 1;
  for (const Token &T : Tokens) {
    std::fill(Next.begin(), Next.end(), 0);
    bool Any = false;
    switch (T.What) {
    case Token::Literal:
      for (size_t I = 0; I + T.Text.size() <= N; ++I)
        if (Cur[I] && S.substr(I).starts_with(T.Text))
          Any = Next[I + T.Text.size()] = 1;
      break;
    case Token::Question:
      for (size_t I = 0; I < N; ++I)
        if (Cur[I] && S[I] != Separator)
          Any = Next[I + 1] = 1;
      break;
    case Token::Star:
    case Token::DoubleStar:
      for (size_t I = 0; I <= N; ++I) {
        Next[I] =
            Cur[I] || (I > 0 && Next[I - 1] &&
                       (T.What == Token::DoubleStar || S[I - 1] != Separator));
        Any |= Next[I];
      }
      break;
    }
    if (!Any)
      return false;
    std::swap(Cur, Next);
  }
  return Cur[N];
}

//===----------------------------------------------------------------------===//
// Configuration
//===----------------------------------------------------------------------===//

std::string UnsafetyScoreConfig::AllowlistEntry::key() const {
  std::string Key = Name.text().str();
  if (File)
    Key += " @ " + File->text().str();
  return Key;
}

static std::string sha256(llvm::StringRef Data) {
  return llvm::toHex(llvm::SHA256::hash(llvm::arrayRefFromStringRef(Data)),
                     /*LowerCase=*/true);
}

static llvm::Error compile(const std::vector<std::string> &Texts,
                           ScorePattern::Kind K,
                           std::vector<ScorePattern> &Out) {
  for (const std::string &T : Texts) {
    llvm::Expected<ScorePattern> P = ScorePattern::create(T, K);
    if (!P)
      return P.takeError();
    Out.push_back(std::move(*P));
  }
  return llvm::Error::success();
}

/// \returns \p Path made absolute (relative to \p Base) and normalized,
/// resolving symbolic links if it exists, as the paths of the summaries are.
static std::string absolutePath(llvm::StringRef Path, llvm::StringRef Base) {
  llvm::SmallString<256> Abs(Path);
  if (!llvm::sys::path::is_absolute(Abs)) {
    Abs = Base;
    llvm::sys::path::append(Abs, Path);
  }
  llvm::sys::fs::make_absolute(Abs);
  llvm::sys::path::remove_dots(Abs, /*remove_dot_dot=*/true);
  llvm::SmallString<256> Real;
  if (!llvm::sys::fs::real_path(Abs, Real))
    Abs = Real;
  // Without a trailing separator, unless it is the root directory.
  while (Abs.size() > 1 && llvm::sys::path::is_separator(Abs.back()))
    Abs.pop_back();
  return std::string(Abs);
}

llvm::Expected<UnsafetyScoreConfig>
UnsafetyScoreConfig::parse(llvm::StringRef Text, llvm::StringRef Path,
                           FileReader Read) {
  std::string Errors;
  auto Handler = [](const llvm::SMDiagnostic &D, void *Context) {
    llvm::raw_string_ostream OS(*static_cast<std::string *>(Context));
    D.print(nullptr, OS, /*ShowColors=*/false);
  };
  RawConfig Raw;
  {
    llvm::yaml::Input In(llvm::MemoryBufferRef(Text, Path), nullptr, Handler,
                         &Errors);
    In >> Raw;
    if (In.error())
      return llvm::createStringError(
          "invalid unsafety score configuration:\n%s",
          llvm::StringRef(Errors).rtrim().str().c_str());
  }

  UnsafetyScoreConfig C;
  C.Version = Raw.Version;
  C.Fingerprint = Text.str();
  llvm::SmallString<256> Directory(llvm::sys::path::parent_path(Path));
  if (Directory.empty())
    Directory = ".";
  if (Raw.Root) {
    C.RootAsWritten = *Raw.Root;
    C.Root = absolutePath(*Raw.Root, Directory);
  }
  llvm::StringRef FileBase =
      C.Root.empty() ? llvm::StringRef(Directory) : llvm::StringRef(C.Root);

  std::string Section;
  llvm::raw_string_ostream OS(Section);
  auto EndSection = [&](llvm::StringRef Name) {
    C.SectionFingerprints[Name.str()] = sha256(Section);
    Section.clear();
  };

  // As written: the same in every checkout.
  OS << C.RootAsWritten;
  EndSection("root");

  if (Raw.Weights) {
    if (Raw.Weights->Default)
      C.Weight.Category.fill(*Raw.Weights->Default);
    for (const auto &[Name, Weight] : Raw.Weights->Categories)
      C.Weight.Category[static_cast<unsigned>(*categoryFromString(Name))] =
          Weight;
    if (Raw.Weights->IndirectCall && Raw.Weights->IndirectCall->Base)
      C.Weight.IndirectBase = *Raw.Weights->IndirectCall->Base;
    if (Raw.Weights->IndirectCall && Raw.Weights->IndirectCall->PerLevel)
      C.Warnings.push_back(
          "'weights.indirect_call.per_level' is deprecated and ignored: the "
          "levels of indirection of the arguments of an indirect call are "
          "charged as lifetime, bounds and escape obligations");
  }
  for (uint64_t W : C.Weight.Category)
    OS << W << ",";
  OS << C.Weight.IndirectBase;
  EndSection("weights");

  std::set<std::string> ComponentNames;
  for (const RawComponent &RC : Raw.Components) {
    if (!ComponentNames.insert(RC.Name).second)
      return llvm::createStringError("component '%s' is defined twice",
                                     RC.Name.c_str());
    Component &Comp = C.Components.emplace_back();
    Comp.Name = RC.Name;
    if (llvm::Error Err =
            compile(RC.Paths, ScorePattern::Kind::Path, Comp.Paths))
      return std::move(Err);
    OS << RC.Name << ":" << llvm::join(RC.Paths, ",") << ";";
  }
  EndSection("components");

  for (const RawFamily &RF : Raw.Conditional) {
    Mechanism M = *mechanismFromString(RF.Family);
    if (llvm::any_of(C.Conditional, [&](const Family &F) { return F.By == M; }))
      return llvm::createStringError(
          "conditional mechanism family '%s' is listed twice",
          RF.Family.c_str());
    Family &F = C.Conditional.emplace_back();
    F.By = M;
    if (llvm::Error Err = compile(RF.ExcludedFiles, ScorePattern::Kind::Path,
                                  F.ExcludedFiles))
      return std::move(Err);
    OS << RF.Family << ":" << llvm::join(RF.ExcludedFiles, ",") << ":";
    for (const RawExpectations &E : RF.Expectations) {
      llvm::SmallString<256> File(E.File);
      if (!llvm::sys::path::is_absolute(File)) {
        File = FileBase;
        llvm::sys::path::append(File, E.File);
      }
      llvm::Expected<std::string> Contents = Read(File);
      if (!Contents)
        return llvm::createStringError(
            "cannot read the expectations file '%s': %s", File.c_str(),
            llvm::toString(Contents.takeError()).c_str());
      auto &Listed = F.Expectations.emplace_back();
      Listed.first = E.File;
      // A directory, whether or not it is written with a trailing '/'.
      std::string Prefix = E.Prefix;
      if (!Prefix.empty() && Prefix.back() != '/')
        Prefix += '/';
      llvm::SmallVector<llvm::StringRef, 64> Lines;
      llvm::StringRef(*Contents).split(Lines, '\n');
      for (auto [I, Line] : llvm::enumerate(Lines)) {
        Line = Line.trim();
        if (Line.empty() || Line.starts_with("#"))
          continue;
        std::string Expected = Prefix + Line.str();
        F.ExpectedPaths.insert(Expected);
        Listed.second.push_back(
            {Expected, E.File, unsigned(I + 1), E.Optional});
      }
      // The file as the configuration names it, so that the fingerprint is
      // the same in every checkout.
      C.Fingerprint += '\0';
      C.Fingerprint += E.File;
      C.Fingerprint += '\0';
      C.Fingerprint += *Contents;
      OS << E.File << ":" << E.Prefix << "=" << sha256(*Contents) << ",";
    }
    OS << ";";
  }
  llvm::sort(C.Conditional,
             [](const Family &L, const Family &R) { return L.By < R.By; });
  EndSection("conditional");

  if (Raw.OpenApi) {
    C.Api.All = Raw.OpenApi->All;
    if (llvm::Error Err =
            compile(Raw.OpenApi->Paths, ScorePattern::Kind::Path, C.Api.Paths))
      return std::move(Err);
    if (llvm::Error Err = compile(Raw.OpenApi->Functions,
                                  ScorePattern::Kind::Name, C.Api.Functions))
      return std::move(Err);
    OS << Raw.OpenApi->All << ":" << llvm::join(Raw.OpenApi->Paths, ",") << ":"
       << llvm::join(Raw.OpenApi->Functions, ",");
  }
  EndSection("open_api");

  if (llvm::Error Err =
          compile(Raw.Exclude, ScorePattern::Kind::Path, C.Exclude))
    return std::move(Err);
  OS << llvm::join(Raw.Exclude, ",");
  EndSection("exclude");

  // Justifications and owners do not change the score.
  std::set<std::string> Keys;
  for (const RawEntry &RE : Raw.Allowlist) {
    llvm::StringRef Leading = llvm::StringRef(RE.Name).split("::").first;
    bool Literal = !Leading.empty();
    for (size_t I = 0; Literal && I < Leading.size(); ++I) {
      if (Leading[I] == '\\')
        ++I;
      else if (Leading[I] == '*' || Leading[I] == '?')
        Literal = false;
    }
    if (!Literal)
      return llvm::createStringError(
          "allowlist entry '%s' needs a literal leading scope (e.g. "
          "'WTF::*Ptr', not '*Ptr')",
          RE.Name.c_str());
    llvm::Expected<ScorePattern> Name =
        ScorePattern::create(RE.Name, ScorePattern::Kind::Name);
    if (!Name)
      return Name.takeError();
    AllowlistEntry E;
    E.Name = std::move(*Name);
    if (RE.File) {
      llvm::Expected<ScorePattern> File =
          ScorePattern::create(*RE.File, ScorePattern::Kind::Path);
      if (!File)
        return File.takeError();
      E.File = std::move(*File);
    }
    if (!Keys.insert(E.key()).second)
      return llvm::createStringError("allowlist entry '%s' is listed twice",
                                     E.key().c_str());
    for (const std::string &D : RE.Discharges) {
      if (llvm::count(RE.Discharges, D) > 1)
        return llvm::createStringError(
            "allowlist entry '%s' discharges '%s' twice", E.key().c_str(),
            D.c_str());
      if (D == IndirectCallName)
        E.IndirectCalls = true;
      else
        E.Categories[static_cast<unsigned>(*categoryFromString(D))] = true;
    }
    E.Discharges = RE.Discharges;
    E.Justification = RE.Justification;
    E.Owner = RE.Owner;
    OS << E.key() << "=" << llvm::join(RE.Discharges, ",") << ";";
    C.Allowlist.push_back(std::move(E));
  }
  EndSection("allowlist");

  C.Fingerprint = sha256(C.Fingerprint);
  return C;
}

bool UnsafetyScoreConfig::isUnderRoot(llvm::StringRef File) const {
  if (Root == "/")
    return File.starts_with("/");
  return !Root.empty() && File.consume_front(Root) && File.starts_with("/");
}

llvm::StringRef UnsafetyScoreConfig::relativePath(llvm::StringRef File) const {
  if (!isUnderRoot(File))
    return File;
  return File.drop_front(Root == "/" ? 1 : Root.size() + 1);
}

std::optional<unsigned>
UnsafetyScoreConfig::componentOf(llvm::StringRef RelPath,
                                 std::optional<unsigned> *Tie) const {
  std::optional<unsigned> Best;
  size_t BestLength = 0;
  if (Tie)
    *Tie = std::nullopt;
  for (auto [I, Comp] : llvm::enumerate(Components))
    for (const ScorePattern &P : Comp.Paths) {
      if (!P.match(RelPath))
        continue;
      size_t Length = P.literalPrefix().size();
      if (!Best || Length > BestLength) {
        Best = I;
        BestLength = Length;
        if (Tie)
          *Tie = std::nullopt;
      } else if (Length == BestLength && *Best != I && Tie && !*Tie) {
        *Tie = I;
      }
    }
  return Best;
}

bool UnsafetyScoreConfig::isExcluded(llvm::StringRef RelPath) const {
  return llvm::any_of(Exclude,
                      [&](const ScorePattern &P) { return P.match(RelPath); });
}

bool UnsafetyScoreConfig::isInForce(Mechanism M,
                                    llvm::StringRef RelPath) const {
  for (const Family &F : Conditional) {
    if (F.By != M)
      continue;
    if (F.ExpectedPaths.contains(RelPath))
      return false;
    return llvm::none_of(F.ExcludedFiles, [&](const ScorePattern &P) {
      return P.match(RelPath);
    });
  }
  return false;
}
