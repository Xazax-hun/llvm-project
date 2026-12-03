//=======- RawPtrRefCheckerRules.h -------------------------------*- C++ -*-==//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The rules by which the RawPtrRef* checkers decide which calls they check and
// which values they accept as protected, shared so that tools other than the
// checkers can tell why the checkers accept a value.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_STATICANALYZER_CHECKERS_WEBKIT_RAWPTRREFCHECKERRULES_H
#define LLVM_CLANG_STATICANALYZER_CHECKERS_WEBKIT_RAWPTRREFCHECKERRULES_H

#include "clang/AST/Type.h"
#include "llvm/ADT/STLFunctionalExtras.h"

namespace clang {
class CallExpr;
class CXXMethodDecl;
class Decl;
class EnsureFunctionAnalysis;
class Expr;
class FunctionDecl;
class ObjCForCollectionStmt;
class PtrRefSafetyModel;
class SourceManager;
class TrivialFunctionAnalysis;
class VarDecl;

/// \returns whether \p MD is a reference counting operation, whose object
/// RawPtrRefCallArgsChecker does not check.
bool isRefCountingOperation(const CXXMethodDecl *MD);

/// \returns whether \p Decl is a lookup method of a WTF container, whose
/// arguments RawPtrRefCallArgsChecker does not check.
bool isMethodOnWTFContainerType(const FunctionDecl *Decl);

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

/// Why RawPtrRefCallArgsChecker accepts an origin of an argument, as found by
/// tryToFindPtrOrigin with StopAtFirstRefCountedObj.
enum class CallArgOriginKind {
  /// It does not: it reports the argument.
  Unsafe,
  /// tryToFindPtrOrigin recognized a safe origin, e.g. a smart pointer.
  SafePtr,
  /// A null pointer.
  NullPtr,
  /// An integer, boolean or Objective-C string literal.
  Literal,
  /// An origin that originOutlivesCall accepts: a local variable, parameter,
  /// `this`, temporary object or const smart pointer member.
  OutlivesCall,
  /// A call to an "ensure" function on a safe object.
  EnsureFunction,
  /// An origin the policy's isSafeExpr accepts.
  SafeExpr,
};

/// Classifies \p Origin, reached with \p IsSafe and
/// \p PtrIsLifetimeBoundToOrigin, of an argument for a parameter of type
/// \p SinkType. \p IsPtrOriginSafe decides whether the object of an "ensure"
/// function call is safe.
CallArgOriginKind
classifyCallArgOrigin(const Expr *Origin, bool IsSafe,
                      bool PtrIsLifetimeBoundToOrigin, QualType SinkType,
                      const PtrRefSafetyModel &Model,
                      const EnsureFunctionAnalysis &EFA,
                      llvm::function_ref<bool(const Expr *)> IsPtrOriginSafe);

/// \returns the fast enumeration statement whose element is declared as \p V
/// as in "for (T *V in Collection)".
const ObjCForCollectionStmt *
findObjCForCollectionStmtOfElement(const VarDecl *V);

/// How a variable guards the value of a raw pointer local variable, for
/// RawPtrRefLocalVarsChecker.
enum class GuardianKind {
  None,
  /// A raw pointer local variable or parameter holding the collection of the
  /// fast enumeration declaring the variable, untouched by its body.
  FastEnumerationCollection,
  /// A local smart pointer (or refcounted string) holding the collection of
  /// the fast enumeration declaring the variable, untouched by its body.
  FastEnumerationOwner,
  /// A local smart pointer declared in a scope enclosing the variable's, not
  /// mutated in the variable's scope.
  EnclosingScopeSmartPtr,
  /// Likewise, a refcounted string class (String, AtomString, ...).
  EnclosingScopeString,
  /// A parameter not mutated in the function.
  Parameter,
};

struct Guardian {
  GuardianKind Kind = GuardianKind::None;
  const VarDecl *Decl = nullptr;
};

/// \returns how the variable \p InitArgOrigin refers to guards \p V, in the
/// function or method \p DeclWithIssue.
Guardian findGuardian(const VarDecl *V, const Expr *InitArgOrigin,
                      const Decl *DeclWithIssue,
                      const PtrRefSafetyModel &Model);

/// Why RawPtrRefLocalVarsChecker accepts an origin of a value of a local
/// variable, as found by tryToFindPtrOrigin without StopAtFirstRefCountedObj.
enum class LocalVarOriginKind {
  /// It does not: it reports the variable.
  Unsafe,
  /// tryToFindPtrOrigin gave no origin.
  NoOrigin,
  /// tryToFindPtrOrigin recognized a safe origin, not through a temporary.
  SafePtr,
  /// `this`.
  This,
  /// A null pointer.
  NullPtr,
  /// An integer literal.
  IntegerLiteral,
  /// A const smart pointer member.
  ConstOwnerMember,
  /// A call to an "ensure" function.
  EnsureFunction,
  /// An origin the policy's isSafeExpr accepts.
  SafeExpr,
  /// A variable guarding \p V, see findGuardian.
  Guarded,
};

/// Classifies \p Origin, reached with \p IsSafe,
/// \p OriginDependsOnFullExpressionTemporary and \p PtrIsLifetimeBoundToOrigin,
/// of a value of the local variable \p V of type \p SinkType in
/// \p DeclWithIssue. Sets \p G to the guardian for Guarded.
LocalVarOriginKind classifyLocalVarOrigin(
    const VarDecl *V, const Expr *Origin, bool IsSafe,
    bool OriginDependsOnFullExpressionTemporary,
    bool PtrIsLifetimeBoundToOrigin, QualType SinkType,
    const Decl *DeclWithIssue, const PtrRefSafetyModel &Model,
    const EnsureFunctionAnalysis &EFA, Guardian *G = nullptr);

} // namespace clang

#endif
