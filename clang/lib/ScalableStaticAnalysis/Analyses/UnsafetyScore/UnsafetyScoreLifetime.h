//===- UnsafetyScoreLifetime.h ----------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Finds the dereferences whose Lifetime obligation clang's lifetime safety
// analysis (-Wlifetime-safety) vouches for, so it is discharged, and the call
// arguments it vouches for, which discharge the Lifetime obligations the
// callee exports for them. It also tells whether the analysis checks the
// `noescape` annotations of a definition (-Wlifetime-safety-noescape), which
// the score only trusts if it does.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORELIFETIME_H
#define LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORELIFETIME_H

#include "UnsafetyScoreNonNull.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include <optional>
#include <utility>
#include <vector>

namespace clang {
class ASTContext;
class Expr;
class FunctionDecl;
class ParmVarDecl;

namespace ssaf {

/// Runs clang's lifetime safety analysis on the functions Sema runs it on to
/// warn, and remembers which dereferences it proves cannot dangle.
///
/// The analysis only reasons about one level of indirection, and only about
/// storage whose end it models. A dereference is proven when:
///  - Sema runs the analysis on the function, and the use-after-scope warning
///    is enabled where it would be emitted (at each borrow the pointer may
///    hold), so the developer would learn about a violation. It must also be
///    enabled at the dereference, which Sema does not require (it only
///    attaches a note there): suppressing the warning around a use is taken
///    as opting that use out;
///  - the function has no control flow the CFG does not model: no `try`
///    (including function-try-blocks) or `__try`, no indirect `goto` or `asm
///    goto`, no call to a `returns_twice` function such as `setjmp`, and it
///    is not a coroutine;
///  - the pointer is a local variable of the function (not a parameter) that
///    is only read, assigned, incremented or decremented: its address is not
///    taken, no reference is bound to it and no lambda or block captures it
///    by reference;
///  - every value the pointer may hold there is the address of an object of
///    the function's own automatic storage (or of a temporary it extends)
///    containing no union, obtained without calls, loads through other
///    pointers, or containers' contents;
///  - pointer arithmetic on the way only moved within an array: it keeps the
///    pointer in the same storage, and leaving the array is a violation of
///    the Bounds obligation the arithmetic has, not of this one;
///  - that object has not ended on any path: its scope has not, and no
///    operation that may end it or reuse its storage happened since it was
///    borrowed. Those are `delete`, destructor and pseudo-destructor calls,
///    placement `new`, and any call or construction given the object (or
///    something reachable from it) through a non-const pointer or reference,
///    or as the object of a non-const member function;
///  - no closure, global, field or other variable the analysis does not
///    follow ever holds the address of the object, and no lambda or block
///    captures it by reference, since anything could end it through them;
///  - the analysis reports no violation about those borrows or this use.
///
/// A pointer argument of a call (or the pointer an argument bound to a
/// reference to a pointer designates) is proven likewise, where the call is
/// made, when it takes the address of, or names, such storage (directly,
/// through pointer arithmetic or a conditional): every value it may have is
/// the address of an object of the function's own automatic storage that has
/// not ended. The same predicate decides dereferences and arguments; they
/// differ in what they query (a dereference only the load of an unaliased
/// local pointer, an argument any expression with origins) and in where: an
/// argument is queried where the call uses it, setting aside what the call
/// itself may do to the object through that argument, which is the callee's
/// concern (its obligations say what it does, see ObjectEnding). It is not
/// proven if the call may also end the object through another of its
/// arguments, or its object, which the callee may do before using it.
///
/// Known gaps: an address escaping into an aggregate or an integer, or a
/// const object ended through a const pointer (destructors may be called on
/// const objects), is not seen.
/// An object an operation in a function may end.
struct ObjectEnding {
  /// A pointer to it, or a glvalue designating it.
  const Expr *Object;
  /// The call or construction given it that may end it, if the operation is
  /// one.
  const Expr *Call = nullptr;
};

/// \returns the objects the operations in the body of \p FD (not of its
/// lambdas, blocks and default arguments) may end, as the analysis below
/// models them: `delete`, destructor and pseudo-destructor calls, placement
/// `new`, and calls or constructions given the object through a non-const
/// pointer or reference, as the object of a non-const member function, or,
/// if it may hold pointers to other objects, by value (a view) or as the
/// object of a const member function (a lambda's `operator()`).
std::vector<ObjectEnding> findEndings(const FunctionDecl &FD);

struct LifetimeProofs {
  llvm::DenseSet<const Expr *> Dereferences;
  llvm::DenseSet<const Expr *> Arguments;
};

class LifetimeSafetyModel {
public:
  explicit LifetimeSafetyModel(ASTContext &Ctx) : Ctx(Ctx) {}

  /// \returns the dereferences among \p Sites in the body of \p FD whose
  /// Lifetime obligation is discharged, and the pointer arguments among
  /// \p Arguments (each a call or construction and an argument of it) that
  /// are proven. The analysis runs at most once per function, and not at all
  /// if Sema does not run it.
  const LifetimeProofs &
  findProven(const FunctionDecl &FD, const DereferenceSites &Sites,
             llvm::ArrayRef<std::pair<const Expr *, const Expr *>> Arguments);

  /// \returns how -Wlifetime-safety-noescape checks the parameter \p P of
  /// the definition \p FD declared `noescape`, as Sema runs the analysis:
  /// Disabled if Sema does not run it on \p FD or the warning is ignored at
  /// \p FD (where Sema decides to check) or at \p P (where it warns);
  /// NotAnalyzed if the analysis does not run (no CFG, or too large);
  /// Fired if it reports \p P; Checked otherwise. The analysis runs at most
  /// once per function, for this and findProven, if findProven runs it
  /// first. The warning only sees a parameter escape through a return, into
  /// a field, a global or the object (`this`).
  AnnotationCheck checkNoEscape(const FunctionDecl &FD, const ParmVarDecl &P);

private:
  /// \returns whether Sema runs the analysis on \p FD.
  bool semaAnalyzes(const FunctionDecl &FD) const;

  ASTContext &Ctx;
  llvm::DenseMap<const FunctionDecl *, LifetimeProofs> Proven;
  /// The parameters the analysis reports escaping despite `noescape`, for
  /// each function it ran on or could not run on (none then).
  llvm::DenseMap<const FunctionDecl *,
                 std::optional<llvm::DenseSet<const ParmVarDecl *>>>
      NoEscapeViolations;
};

} // namespace ssaf
} // namespace clang

#endif // LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORELIFETIME_H
