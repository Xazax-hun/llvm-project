//=======- RawPtrRefCheckerRules.h -------------------------------*- C++ -*-==//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The rules by which RawPtrRefCallArgsChecker decides which calls it checks
// and which arguments it accepts as protected, shared so that tools other
// than the checker can tell whether it accepts an argument.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_STATICANALYZER_CHECKERS_WEBKIT_RAWPTRREFCHECKERRULES_H
#define LLVM_CLANG_STATICANALYZER_CHECKERS_WEBKIT_RAWPTRREFCHECKERRULES_H

#include "clang/AST/Type.h"
#include "llvm/ADT/STLFunctionalExtras.h"

namespace clang {
class CallExpr;
class CXXMethodDecl;
class EnsureFunctionAnalysis;
class Expr;
class FunctionDecl;
class PtrRefSafetyModel;
class SourceManager;
class TrivialFunctionAnalysis;

/// \returns whether \p MD is a reference counting operation, whose object
/// RawPtrRefCallArgsChecker does not check.
bool isRefCountingOperation(const CXXMethodDecl *MD);

/// \returns whether RawPtrRefCallArgsChecker skips the call or construction
/// \p CE with \p NumArgs arguments of \p Callee (which may be null): it does
/// not check its arguments, including the object of a member call.
bool shouldSkipCallArgs(const Expr *CE, unsigned NumArgs,
                        const FunctionDecl *Callee,
                        const PtrRefSafetyModel &Model,
                        const TrivialFunctionAnalysis &TFA,
                        const SourceManager &SM);

/// \returns whether RawPtrRefCallArgsChecker looks at the arguments of the
/// call \p CE at all (shouldSkipCallArgs decides which it then skips): it
/// does for a call with a direct callee, and for an indirect call only when
/// the declaration the callee refers to, if any, has a prototype. A call
/// whose callee is a call, a subscript, a conditional or a `->*` whose
/// right-hand side is not a declaration is not checked.
bool callArgsCheckerVisitsCall(const CallExpr *CE);

/// \returns whether RawPtrRefCallArgsChecker accepts \p Origin, reached
/// with \p IsSafe and \p PtrIsLifetimeBoundToOrigin by tryToFindPtrOrigin
/// with StopAtFirstRefCountedObj, of an argument for a parameter of type
/// \p SinkType. \p IsPtrOriginSafe decides whether the object of an "ensure"
/// function call is safe.
bool isCallArgOriginSafe(
    const Expr *Origin, bool IsSafe, bool PtrIsLifetimeBoundToOrigin,
    QualType SinkType, const PtrRefSafetyModel &Model,
    const EnsureFunctionAnalysis &EFA,
    llvm::function_ref<bool(const Expr *)> IsPtrOriginSafe);

} // namespace clang

#endif
