//===- UnsafetyScoreSafeBuffers.h -------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The operations the C++ Safe Buffers programming model (-Wunsafe-buffer-usage)
// considers unsafe, as found by clang's UnsafeBufferUsage analysis, and whether
// the developer suppressed the warning about them.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORESAFEBUFFERS_H
#define LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORESAFEBUFFERS_H

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"

namespace clang {
class ASTContext;
class Decl;
class Preprocessor;
class Stmt;

namespace ssaf {

/// What the Safe Buffers model reports about one operation.
struct SafeBuffersReport {
  /// Whether the extractor charges a Bounds obligation for this kind of
  /// operation itself: raw pointer arithmetic and subscripts, and subscripts
  /// of `std::unique_ptr<T[]>`. The others are calls to unsafe libc functions,
  /// calls to functions and constructors annotated
  /// `[[clang::unsafe_buffer_usage]]`, and container constructions.
  bool Charged = false;
  /// Whether the developer suppressed the warning: Sema analyzes the code,
  /// the warning is enabled where it would be emitted, but the operation is
  /// in an opt-out region.
  bool Suppressed = false;
};

/// Runs clang's UnsafeBufferUsage analysis and remembers what it reports for
/// a translation unit. What is reported depends on the enabled warnings only
/// for raw pointer operations, which the extractor charges regardless.
class SafeBuffersModel {
public:
  /// \p PP is the preprocessor of the compilation, if any, which knows the
  /// opt-out regions.
  SafeBuffersModel(ASTContext &Ctx, const Preprocessor *PP)
      : Ctx(Ctx), PP(PP) {}

  /// Makes sure the operations of \p D, a function, block, variable or field,
  /// are reported. The analysis runs at most once per declaration, and a
  /// lambda in a function is analyzed with the function, except in the
  /// specialization of a generic lambda, which it does not analyze.
  void analyze(const Decl *D);

  /// \returns the report about \p S, or null if the model does not consider
  /// it unsafe. The declaration whose code \p S is part of must have been
  /// analyzed.
  const SafeBuffersReport *lookup(const Stmt *S) const {
    auto It = Reports.find(S);
    return It == Reports.end() ? nullptr : &It->second;
  }

private:
  /// \returns whether Sema runs the analysis on \p D to warn, so that an
  /// opt-out region in it may suppress a warning.
  bool semaWarnsIn(const Decl *D) const;

  /// Reports, in the body of \p D that the analysis does not see, the calls
  /// and constructions it may report: of functions annotated
  /// `[[clang::unsafe_buffer_usage]]`, and of functions that may be of the C
  /// library.
  void reportConservatively(const Decl *D);

  ASTContext &Ctx;
  const Preprocessor *PP;
  llvm::DenseSet<const Decl *> Analyzed;
  llvm::DenseMap<const Stmt *, SafeBuffersReport> Reports;
};

} // namespace ssaf
} // namespace clang

#endif // LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORESAFEBUFFERS_H
