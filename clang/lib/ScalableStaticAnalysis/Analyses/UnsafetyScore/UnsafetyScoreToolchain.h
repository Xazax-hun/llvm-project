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
// The score is an estimate: a sanitizer that stops the program in a function
// is taken to trap every operation of the function it covers, whatever
// details of code generation may drop some checks. AddressSanitizer is not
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

namespace clang {
class ASTContext;
class CodeGenOptions;
class Decl;
class FunctionDecl;

namespace ssaf {

/// Answers, for the contributor being collected, whether a check that stops
/// the program covers an operation.
class TrapOracle {
public:
  /// \p CodeGenOpts may be null when the AST is not being compiled, in which
  /// case nothing traps.
  TrapOracle(ASTContext &Ctx, const CodeGenOptions *CodeGenOpts);
  ~TrapOracle();

  /// Restricts the checks to those enabled in the function \p D, not those
  /// its `no_sanitize` attribute disables. Other contributors (variables,
  /// records) are emitted in functions of their own, so nothing traps in them.
  void enter(const Decl *D);

  /// \returns whether every check in \p Kinds stops the program at \p Loc in
  /// the current contributor, unless the ignorelist names the main file, the
  /// function (by its mangled name), or the location of the function or of
  /// \p Loc.
  bool trappedBySanitizer(SanitizerMask Kinds, SourceLocation Loc) const;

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
  /// The current function, its mangled name and the name of the main file,
  /// for the ignorelist.
  const FunctionDecl *Function = nullptr;
  std::string FunctionName;
  std::string MainFile;
};

} // namespace ssaf
} // namespace clang

#endif // LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORETOOLCHAIN_H
