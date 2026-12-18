//===- UnsafetyScoreSystem.h ------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Tells which code is system code, which the unsafety score does not score but
// models as a library where it is used: code in a file whose real path is
// under one of the system roots of the translation unit (SystemRoots). See
// UnsafetyScoreModel.md, "System code".
//
// Only root membership counts, not clang's notion of a system header
// (SourceManager::isInSystemHeader): `#pragma clang system_header`, `-isystem`
// and line markers are within reach of the code being scored. The file tested
// is the one the source manager read, not the presumed file of a line marker.
//
// A declaration is tested at the expansion location of its definition when the
// translation unit has one (an instantiation at its pattern's), otherwise at
// any of its declarations, so it is system code or not the same way everywhere
// in the translation unit.
//
// Paths are compared as the file system resolves them, component by
// component; a root that does not exist is compared as written,
// case-insensitively on macOS and Windows.
//
// clang's own analyses keep clang's notion of a system header and stay silent
// there (DiagnosticsEngine::isIgnored, Sema skipping lifetime safety, the
// WebKit checkers' shouldSkipCallArgs), so the extractor never credits their
// silence: such a file costs at least as much as if clang did not call it a
// system header. UnsafeBufferUsage is run by the extractor itself, everywhere.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORESYSTEM_H
#define LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORESYSTEM_H

#include "clang/Basic/SourceLocation.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/StringRef.h"
#include <string>
#include <vector>

namespace clang {
class Decl;
class FileManager;
class HeaderSearchOptions;
class SourceManager;

namespace ssaf {

/// \returns the system roots the compilation \p Opts implies, those that
/// exist: the sysroot (but `/`), the compiler's builtin headers, the libc++
/// of its toolchain and the driver's `-internal-externc-isystem` directories.
/// The driver's `-internal-isystem` directories (libstdc++, target-specific
/// libc++, `/usr/local/include`) are not used: they make the same entries as
/// `-isystem` on a directory of the project.
std::vector<SystemRoot> getDefaultSystemRoots(const HeaderSearchOptions &Opts,
                                              FileManager &FM);

/// Tells whether a location is in system code (see the file comment).
class SystemRoots {
public:
  /// The roots are \p Derived (getDefaultSystemRoots) and the directories
  /// \p Given, made absolute and resolved by the file manager of \p SM (one
  /// that does not exist is taken as written, made absolute). A root under
  /// another is left out.
  SystemRoots(const SourceManager &SM, std::vector<SystemRoot> Derived,
              llvm::ArrayRef<std::string> Given);

  /// \returns whether \p Loc, as its expansion location, is in a file whose
  /// real path is under a root.
  bool isSystem(SourceLocation Loc) const;
  /// \returns whether \p Loc, as its spelling location, is in such a file:
  /// a token a system macro's body spells, wherever it is expanded.
  bool isSpelledInSystem(SourceLocation Loc) const;
  /// \returns whether the declaration \p D is system code: its definition,
  /// if the translation unit has one, otherwise any of its declarations.
  bool isSystem(const Decl *D) const;

  /// The roots, sorted by path and unique.
  llvm::ArrayRef<SystemRoot> roots() const { return Roots; }

  /// \returns whether the path \p Path is \p Root or under it, comparing as
  /// the file comment says (case-insensitively if \p FoldCase on macOS and
  /// Windows).
  static bool isUnder(llvm::StringRef Path, llvm::StringRef Root,
                      bool FoldCase = false);

private:
  bool isUnderRoot(llvm::StringRef Path) const;
  bool isSystemFile(FileID File) const;

  const SourceManager &SM;
  std::vector<SystemRoot> Roots;
  /// For each of Roots, whether it did not exist (compared as written).
  std::vector<bool> Missing;
  mutable llvm::DenseMap<FileID, bool> Files;
  mutable llvm::DenseMap<const Decl *, bool> Decls;
};

} // namespace ssaf
} // namespace clang

#endif // LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORESYSTEM_H
