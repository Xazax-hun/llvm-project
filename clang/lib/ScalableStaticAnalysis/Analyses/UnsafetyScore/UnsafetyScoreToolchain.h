//===- UnsafetyScoreToolchain.h ---------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Tells which obligations the compilation makes trap: a sanitizer that cannot
// recover, or -ftrapv, stops the program before the undefined behavior.
//
// Whether code generation emits a check depends on many details, so the
// answers err on the side of "not trapped". AddressSanitizer is not
// considered: it misses some invalid accesses, e.g. to memory that is reused
// after leaving its quarantine.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORETOOLCHAIN_H
#define LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORETOOLCHAIN_H

#include "clang/AST/Mangle.h"
#include "clang/Basic/Sanitizers.h"
#include "clang/Basic/SourceLocation.h"
#include <memory>
#include <string>
#include <vector>

namespace clang {
class ASTContext;
class CodeGenOptions;
class Decl;

namespace ssaf {

/// Answers, for the contributor being collected, whether a check that stops
/// the program covers an operation.
class TrapOracle {
public:
  /// \p CodeGenOpts may be null when the AST is not being compiled, in which
  /// case nothing traps.
  TrapOracle(ASTContext &Ctx, const CodeGenOptions *CodeGenOpts);
  ~TrapOracle();

  /// Restricts the checks to those code generation emits in the function
  /// \p D, e.g. not those its `no_sanitize` attribute or the ignorelist
  /// disables. Other contributors (variables, records) are emitted in
  /// functions of their own, so nothing traps in them.
  void enter(const Decl *D);

  /// \returns whether every check in \p Kinds stops the program at \p Loc in
  /// the current contributor.
  bool trappedBySanitizer(SanitizerMask Kinds, SourceLocation Loc) const;

  /// \returns whether every check in \p Kinds is enabled in the current
  /// contributor, whether it stops the program or not. When a check is, code
  /// generation may emit it instead of another (e.g. nonnull-attribute
  /// instead of nullability-arg), so the other does not trap.
  bool checksInContributor(SanitizerMask Kinds) const {
    return Function && (EnabledInDecl & Kinds) == Kinds;
  }

  /// \returns whether signed addition, subtraction, multiplication and
  /// negation trap on overflow because of -ftrapv in the current contributor.
  bool trappedByTrapv() const;

private:
  ASTContext &Ctx;
  std::unique_ptr<MangleContext> Mangler;
  /// The checks that stop the program, in the compilation and in the current
  /// contributor.
  SanitizerMask Stopping, StoppingInDecl;
  /// The checks enabled in the current contributor, whether they stop or not.
  SanitizerMask EnabledInDecl;
  /// Whether -ftrapv applies at all.
  bool Trapv = false;
  /// The current function, its mangled names (one per constructor or
  /// destructor variant) and the name of the main file, for the ignorelist.
  const Decl *Function = nullptr;
  std::vector<std::string> FunctionNames;
  std::string MainFile;
};

} // namespace ssaf
} // namespace clang

#endif // LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORETOOLCHAIN_H
