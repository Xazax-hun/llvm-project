//===- UnsafetyScoreSystem.h ------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Tells which code is system code: the standard library, the SDK and the
// compiler's own headers, which the unsafety score does not score but trusts
// as a library, modeling it where it is used (its preconditions, what its
// functions store, what its hardening checks, what it calls back).
//
// System code is code in a file whose real path is under one of the system
// roots of the translation unit (SystemRoots): directories derived from the
// compilation (getDefaultSystemRoots: the sysroot, the compiler's builtin
// headers, the libc++ of its toolchain and the C system include directories
// of the driver), and those the project adds with
// `--ssaf-unsafety-system-root=<dir>` (a third-party SDK it trusts, say).
// Root membership is the only thing that counts:
//  - What clang calls a system header (SourceManager::isInSystemHeader) is
//    not: `#pragma clang system_header`, `-isystem` (and `-isystem-after`,
//    `-iwithsysroot`, `-cxx-isystem`, ...) naming a directory of the
//    project, and line markers (`# 1 "foo.h" 3`) are all within the reach of
//    the code being scored, so a file they make a system header outside the
//    roots is scored as any other. Line markers do not even change the file
//    tested: it is the file the source manager read (with its real path),
//    not the presumed file a line marker names, so preprocessed source is
//    scored as one user file.
//  - A file under a root is system code even if it is not included as a
//    system header (with `-I`, say): its path says which library it is, the
//    flag only how it was found.
//  - A file is only system code if its contents are those of the file at
//    its real path: one that does not exist there (a name a virtual file
//    system overlay makes up, a file `-remap-file` makes up), and one whose
//    contents are replaced (by `-remap-file`, or by a module or precompiled
//    header that embeds them, which may have been built with an overlay
//    giving the project's files the names of system headers), are scored.
// A declaration is tested at its location, as clang tests it: the expansion
// location of where it is declared (the file containing the outermost macro
// expansion), and an instantiation of a template at its pattern's location,
// so that a template of the standard library instantiated with types of the
// project stays system code, while one of the project instantiated with
// standard types does not. A macro of the project expanded in a system file
// (a configuration hook of the library, say) is therefore system code there:
// only what the library chooses to expand is, as it is the library's code.
// A function, class or variable is tested at its definition when the
// translation unit has one (the pattern's, for an instantiation), whichever
// declaration names it, so that it is system code or not the same way
// everywhere in the translation unit: one a system header declares and the
// project defines is the project's. One the translation unit has no
// definition of is system code if a declaration of it is; a function of
// them may still be defined by the link unit (isDeclaredOnly), which the
// extractor records its calls for, making what the model of the library
// charges at them conditional on the link unit not defining it. Only what
// is charged at the call is: what the extractor trusts about the function
// elsewhere (the nullability its system declaration says, without checking
// that other translation units see the same; what a value its constructor
// makes holds) stays as for any system function.
// A location in no file (the predefines, a declaration clang makes
// implicitly) is not system code.
//
// Paths are compared as the file system resolves them (symbolic links
// resolved, `.` and `..` removed), exactly, path component by path
// component; a root that does not exist, whose path cannot be resolved, is
// compared as written (made absolute, with native separators),
// case-insensitively on macOS and Windows, whose file systems usually are.
// Each translation unit records its roots (TranslationUnitFacts), so that
// reports show them and warn if the translation units of a link unit used
// different roots.
//
// What clang's own analyses say about code clang calls a system header can
// differ: they are upstream and keep clang's notion, so the extractor never
// credits their silence about a file it scores:
//  - DiagnosticsEngine::isIgnored, which gates every oracle (an obligation is
//    only discharged by an analysis whose warning is enabled where it would
//    be emitted), says most warnings are ignored in a system header (unless
//    -Wsystem-headers) and in the expansion of a macro defined in one: the
//    oracle then discharges nothing there;
//  - Sema runs neither the lifetime safety analysis nor the Safe Buffers
//    analysis it warns with on functions of system headers
//    (LifetimeSafetyModel::semaAnalyzes and SafeBuffersModel::semaWarnsIn
//    mirror that), so they discharge or suppress nothing there;
//  - the WebKit checkers skip calls in system headers (shouldSkipCallArgs),
//    so the conditional WebKit mechanisms decide nothing there;
//  - the extractor runs UnsafeBufferUsage itself on what it scores, whatever
//    clang calls it, so the operations it finds are charged everywhere.
// Each of them only ever withholds a credit in a file clang calls a system
// header and the score does not: such a file costs at least as much as it
// would if clang did not call it one.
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
class FunctionDecl;
class HeaderSearchOptions;
class SourceManager;

namespace ssaf {

/// \returns the system roots the compilation \p Opts implies, those that
/// exist:
///  - the sysroot (`-isysroot`, `--sysroot`; not `/`, which would make
///    every file system code, so a compilation for the host without a
///    sysroot has none of its own);
///  - the builtin headers of the compiler (`<resource dir>/include`) and the
///    libc++ of its toolchain (`include/c++/v1` beside the `lib` the
///    resource dir is in, where the driver finds it);
///  - the C system include directories of the driver
///    (`-internal-externc-isystem`, which only the driver passes): on Linux,
///    `/usr/include` and its multiarch directories, which trusts whatever
///    the system has installed there, the headers of `-dev` packages
///    included. libstdc++ is only trusted where it is under one of them (as
///    `/usr/include/c++/<version>` is on Debian and its derivatives): the
///    driver adds it with `-internal-isystem`, as it does the target
///    specific directories of libc++ and `/usr/local/include`, which make
///    the same entries as `-isystem` on a directory of the project, so they
///    are not used.
/// Each records what it is (SystemRoot::Identity) and whether it looks like
/// what its kind says (SystemRoot::Unexpected).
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

  /// \returns whether \p Loc, as its expansion location, is in a file under
  /// a root whose contents are those of the file on disk.
  bool isSystem(SourceLocation Loc) const;
  /// \returns whether the declaration \p D is system code: its definition,
  /// if the translation unit has one, otherwise any of its declarations.
  bool isSystem(const Decl *D) const;

  /// \returns whether \p FD is system code only by a declaration: the
  /// translation unit has no definition of it, which another translation
  /// unit of the project may have. Not an instantiation of a template,
  /// which is system code's wherever it is instantiated.
  bool isDeclaredOnly(const FunctionDecl *FD) const;

  /// The roots, sorted by path and unique.
  llvm::ArrayRef<SystemRoot> roots() const { return Roots; }

  /// \returns whether the path \p Path is \p Root or under it, comparing as
  /// the file comment says (case-insensitively if \p FoldCase on macOS and
  /// Windows).
  static bool isUnder(llvm::StringRef Path, llvm::StringRef Root,
                      bool FoldCase = false);

private:
  bool isUnderRoot(llvm::StringRef Path) const;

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
