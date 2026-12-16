//===- UnsafetyScoreSystem.cpp --------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "UnsafetyScoreSystem.h"
#include "clang/AST/Decl.h"
#include "clang/Basic/FileManager.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Lex/HeaderSearchOptions.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/VirtualFileSystem.h"

using namespace clang;
using namespace ssaf;

namespace path = llvm::sys::path;

/// \returns the real path of the directory \p Dir, if it exists and the file
/// system can resolve it.
static std::optional<std::string> resolveExisting(llvm::StringRef Dir,
                                                  FileManager &FM) {
  if (Dir.empty() || !FM.getOptionalDirectoryRef(Dir))
    return std::nullopt;
  llvm::SmallString<256> Real;
  if (FM.getVirtualFileSystem().getRealPath(Dir, Real))
    return std::nullopt;
  return std::string(Real);
}

/// \returns \p Dir as written: absolute, with native separators, without
/// `.`, `..` and trailing separators.
static std::string asWritten(llvm::StringRef Dir, FileManager &FM) {
  llvm::SmallString<256> Path(Dir);
  path::native(Path);
  FM.makeAbsolutePath(Path, /*Canonicalize=*/true);
  while (Path.size() > path::root_path(Path).size() &&
         path::is_separator(Path.back()))
    Path.pop_back();
  return std::string(Path);
}

std::vector<SystemRoot>
ssaf::getDefaultSystemRoots(const HeaderSearchOptions &Opts, FileManager &FM) {
  std::vector<SystemRoot> Roots;
  auto Add = [&](llvm::StringRef Dir, SystemRootKind Kind) {
    std::optional<std::string> Real = resolveExisting(Dir, FM);
    // The root of the file system (the sysroot of a compilation for the
    // host) would make every file system code.
    if (Real && *Real != path::root_path(*Real))
      Roots.push_back({std::move(*Real), Kind});
  };
  Add(Opts.Sysroot, SystemRootKind::Sysroot);
  if (std::optional<std::string> Resources =
          resolveExisting(Opts.ResourceDir, FM)) {
    llvm::SmallString<256> Builtin(*Resources);
    path::append(Builtin, "include");
    Add(Builtin, SystemRootKind::Builtin);
    // <prefix>/lib/clang/<version> -> <prefix>/include/c++/v1.
    llvm::StringRef ClangDir = path::parent_path(*Resources);
    llvm::StringRef Lib = path::parent_path(ClangDir);
    if (path::filename(ClangDir) == "clang" &&
        path::filename(Lib).starts_with("lib")) {
      llvm::SmallString<256> LibCxx(path::parent_path(Lib));
      path::append(LibCxx, "include", "c++", "v1");
      Add(LibCxx, SystemRootKind::ToolchainLibcxx);
    }
  }
  // Prefixed by the sysroot as InitHeaderSearch::AddPath does.
  bool HasSysroot = !Opts.Sysroot.empty() && Opts.Sysroot != "/";
  for (const HeaderSearchOptions::Entry &E : Opts.UserEntries) {
    if (E.Group != frontend::ExternCSystem || E.IsFramework)
      continue;
    llvm::SmallString<256> Dir;
    if (!E.IgnoreSysRoot && HasSysroot && path::is_absolute(E.Path))
      Dir = Opts.Sysroot;
    Dir += E.Path;
    Add(Dir, SystemRootKind::Driver);
  }
  return Roots;
}

SystemRoots::SystemRoots(const SourceManager &SM,
                         std::vector<SystemRoot> Derived,
                         llvm::ArrayRef<std::string> Given)
    : SM(SM) {
  FileManager &FM = SM.getFileManager();
  // Each root, and whether it is missing.
  std::vector<std::pair<SystemRoot, bool>> All;
  for (SystemRoot &R : Derived)
    All.push_back({std::move(R), false});
  for (const std::string &Dir : Given) {
    if (Dir.empty())
      continue;
    std::optional<std::string> Real = resolveExisting(Dir, FM);
    All.push_back(
        {{Real ? *Real : asWritten(Dir, FM), SystemRootKind::Given}, !Real});
  }
  // By path, then by kind: the first of a path is the most specific kind,
  // and a root comes after those it is under.
  llvm::sort(All, [](const auto &L, const auto &R) {
    return std::tie(L.first.Path, L.first.Kind) <
           std::tie(R.first.Path, R.first.Kind);
  });
  for (auto &[R, IsMissing] : All) {
    bool Covered = false;
    for (auto [Kept, KeptMissing] : llvm::zip(Roots, Missing))
      Covered |= isUnder(R.Path, Kept.Path, KeptMissing);
    if (Covered)
      continue;
    Roots.push_back(std::move(R));
    Missing.push_back(IsMissing);
  }
}

bool SystemRoots::isUnder(llvm::StringRef Path, llvm::StringRef Root,
                          bool FoldCase) {
#if !defined(__APPLE__) && !defined(_WIN32)
  FoldCase = false;
#endif
  if (Root.empty() || (FoldCase ? !Path.starts_with_insensitive(Root)
                                : !Path.starts_with(Root)))
    return false;
  // Whole path components: "/sdk" is not a root of "/sdk2/a.h".
  return Path.size() == Root.size() || path::is_separator(Path[Root.size()]) ||
         path::is_separator(Root.back());
}

bool SystemRoots::isUnderRoot(llvm::StringRef Path) const {
  for (auto [Root, IsMissing] : llvm::zip(Roots, Missing))
    if (isUnder(Path, Root.Path, IsMissing))
      return true;
  return false;
}

bool SystemRoots::isSystem(SourceLocation Loc) const {
  if (Loc.isInvalid() || Roots.empty())
    return false;
  return isSystemFile(SM.getFileID(SM.getExpansionLoc(Loc)));
}

bool SystemRoots::isSpelledInSystem(SourceLocation Loc) const {
  if (Loc.isInvalid() || Roots.empty())
    return false;
  return isSystemFile(SM.getFileID(SM.getSpellingLoc(Loc)));
}

bool SystemRoots::isSystemFile(FileID File) const {
  auto [It, Inserted] = Files.try_emplace(File, false);
  if (!Inserted)
    return It->second;
  OptionalFileEntryRef Entry = SM.getFileEntryRefForID(File);
  if (!Entry)
    return false;
  llvm::SmallString<256> Real;
  if (SM.getFileManager().getVirtualFileSystem().getRealPath(Entry->getName(),
                                                             Real))
    return false;
  return It->second = isUnderRoot(Real);
}

/// \returns the definition of \p FD the translation unit has, or that of the
/// template it is instantiated from.
static const FunctionDecl *getDefinitionOf(const FunctionDecl *FD) {
  if (const FunctionDecl *Def = FD->getDefinition())
    return Def;
  if (const FunctionDecl *Pattern =
          FD->getTemplateInstantiationPattern(/*ForDefinition=*/false))
    return Pattern->getDefinition();
  return nullptr;
}

bool SystemRoots::isSystem(const Decl *D) const {
  if (Roots.empty())
    return false;
  // A parameter is its function's.
  if (const auto *P = dyn_cast<ParmVarDecl>(D))
    if (const auto *FD = dyn_cast<FunctionDecl>(P->getDeclContext()))
      D = FD;
  const Decl *Def;
  if (const auto *FD = dyn_cast<FunctionDecl>(D))
    Def = getDefinitionOf(FD);
  else if (const auto *TD = dyn_cast<TagDecl>(D))
    Def = TD->getDefinition();
  else if (const auto *VD = dyn_cast<VarDecl>(D))
    Def = VD->getDefinition();
  else
    return isSystem(D->getLocation());
  if (Def)
    return isSystem(Def->getLocation());
  auto [It, Inserted] = Decls.try_emplace(D->getCanonicalDecl(), false);
  if (Inserted)
    It->second = llvm::any_of(D->redecls(), [&](const Decl *R) {
      return isSystem(R->getLocation());
    });
  return It->second;
}
