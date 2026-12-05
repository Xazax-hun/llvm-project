//===- UnsafetyScoreSafeBuffers.h -------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The operations the C++ Safe Buffers programming model (-Wunsafe-buffer-usage)
// considers unsafe, as found by clang's UnsafeBufferUsage analysis.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORESAFEBUFFERS_H
#define LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORESAFEBUFFERS_H

#include "llvm/ADT/DenseSet.h"

namespace clang {
class Decl;
class Stmt;

namespace ssaf {

/// Runs clang's UnsafeBufferUsage analysis and remembers what it reports for
/// a translation unit. What is reported depends on the enabled warnings only
/// for raw pointer operations, which the extractor charges regardless.
/// Suppressing a warning (an opt-out region) changes nothing.
class SafeBuffersModel {
public:
  /// Makes sure the operations of \p D, a function, block, variable or field,
  /// are reported. The analysis runs at most once per declaration, and a
  /// lambda in a function is analyzed with the function.
  void analyze(const Decl *D);

  /// \returns whether the model considers \p S unsafe and the extractor does
  /// not charge it itself: a call to an unsafe libc function, a call to a
  /// function or constructor annotated `[[clang::unsafe_buffer_usage]]`, or a
  /// container construction. The declaration whose code \p S is part of must
  /// have been analyzed.
  bool reports(const Stmt *S) const { return Reports.contains(S); }

private:
  llvm::DenseSet<const Decl *> Analyzed;
  llvm::DenseSet<const Stmt *> Reports;
};

} // namespace ssaf
} // namespace clang

#endif // LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORESAFEBUFFERS_H
