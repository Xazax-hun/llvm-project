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
#include "clang/Basic/SourceLocation.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallVector.h"
#include <optional>
#include <utility>
#include <vector>

namespace clang {
class ASTContext;
class Decl;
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
///    containing no union (but for an owner class, `[[gsl::Owner]]`, whose
///    contents are what is borrowed), obtained without loads through other
///    pointers or containers' contents, and without calls but those the
///    analysis propagates borrows through (see Lifetimebound below);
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
/// A by-value argument of class type (a struct of pointers, say) is proven
/// when it is a braced list (`f(Box{&x})`), or a local variable initialized
/// by one and used for nothing but being copied into such arguments (or
/// reading its fields that hold no pointers), and every pointer its fields
/// (and those of the structs they hold by value) are initialized with is
/// proven, or is null or static storage (which the caller decides): where
/// the call is made for a braced list, where the variable is initialized and
/// where the call copies it for a variable. A call given such an argument
/// may end what its pointers point to, as for a pointer argument.
///
/// Lifetimebound: the analysis propagates the borrows of the arguments of a
/// call for `lifetimebound` parameters (and of its object, for a method
/// declared `lifetimebound`, including clang's inference for the standard
/// library and libc++'s `_LIBCPP_LIFETIMEBOUND`) into its result, taking it
/// to borrow only from them (what it borrows from its other arguments, which
/// is a violation of the annotation that its own warnings would report in
/// the callee, is not seen). So the result of such a call is a value of the
/// pointer as any other, alive while what it borrows is; and the call is
/// trusted not to end the object it is given for such a parameter (its own
/// result would dangle). It may still invalidate what that object owns (a
/// container growing, `int *a = grow(v); grow(v); *a`), so at the call every
/// other borrow of the object made before it (what earlier calls returned,
/// in a loop too) is no longer exact; only what the call is given and
/// returns is. Either relies on the annotations of the callee: a
/// dereference so proven names it (LifetimeProofs::Trusting), and one
/// relying on several callees is not proven. What a call given an argument
/// whose use the analysis reports returns is not proven either (it may
/// dangle, whatever it borrows). Nothing relying on an annotation proves an
/// argument (there is no way to record the trust there), so an argument
/// relying on one is not proven.
///
/// Views: the analysis gives a view (a class annotated `[[gsl::Pointer]]`)
/// the borrows of what it views. An access through a view (see
/// getAccessedView in UnsafetyScoreLibrary.h) is proven as a dereference is,
/// where the access uses the view, when it is a local view variable that is
/// only copied or given to const member functions of the library (which
/// change nothing and end nothing), a temporary, or what a call returns. The
/// access of a range-based for over a view is proven when what the view
/// borrows where the loop reads it is alive at each iteration (the loop's
/// own variables and the iterators of the library end nothing); a
/// view argument (or the object of an accessor of a view of the scored code)
/// is proven as a pointer argument is. Only copies, braced lists of one
/// pointer and the constructors of the views of the library are taken to
/// view exactly what they are given; a view built by a constructor of the
/// scored code is not proven. A view of elements it cannot change
/// (`std::string_view`, `std::span<const T>`) given by value ends nothing, as
/// a pointer to const, and neither does a function of the library given one
/// of its views (`it != end`). A pointer bound to a const reference argument
/// stays unaliased.
///
/// Known gaps: an address escaping into an aggregate (but by-value
/// arguments as above) or an integer, or a const object ended through a
/// const pointer (destructors may be called on const objects), is not seen.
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
  /// For each dereference proven relying on the `lifetimebound` annotations
  /// of a callee, that callee.
  llvm::DenseMap<const Expr *, const FunctionDecl *> Trusting;
  /// For each by-value argument of class type that is a braced list or a
  /// local variable as above, the pointers its fields are initialized with,
  /// and whether each is proven (one that is not may still be null, or
  /// point to static storage, which the caller decides).
  llvm::DenseMap<const Expr *,
                 llvm::SmallVector<std::pair<const Expr *, bool>, 2>>
      Aggregates;
};

class LifetimeSafetyModel {
public:
  explicit LifetimeSafetyModel(ASTContext &Ctx) : Ctx(Ctx) {}

  /// \returns the dereferences among \p Sites in the body of \p FD whose
  /// Lifetime obligation is discharged, and the pointer arguments among
  /// \p Arguments (each a call or construction and an argument of it) that
  /// are proven, and those of the by-value arguments of class type among
  /// them that are braced lists or local variables initialized by one. The
  /// analysis runs at most once per function, and not at all if Sema does
  /// not run it.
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

  /// \returns how the analysis checks the `lifetimebound` annotation of the
  /// definition \p FD on \p Annotated, a parameter of it or, for the
  /// implicit object parameter, \p FD itself, written at \p AttrLoc. No
  /// warning checks that the result only borrows from such parameters, so
  /// the warnings that check what they can must all be enabled and silent:
  /// -Wlifetime-safety-lifetimebound-violation (the annotated parameter is
  /// returned), -Wlifetime-safety-suggestions (no other parameter, nor the
  /// object, is returned unannotated) and -Wlifetime-safety-return-stack-addr
  /// (no local storage is). Disabled if Sema does not run the analysis on
  /// \p FD or one of them is ignored at \p FD (where Sema decides to
  /// check), or the first at \p AttrLoc (where it warns); NotAnalyzed if the
  /// analysis does not run; Fired if one of them reports anything about
  /// \p Annotated or \p FD; Checked otherwise. What the result borrows from
  /// a call it returns the result of, or from what the analysis does not
  /// model (a global, what a parameter points to), is not seen; nor is a
  /// result that is the annotated parameter on some paths and something
  /// else on others (a global, what `new` allocates, an unannotated field
  /// or call): only an unannotated parameter or local storage returned is
  /// reported.
  AnnotationCheck checkLifetimeBound(const FunctionDecl &FD,
                                     const Decl &Annotated,
                                     SourceLocation AttrLoc);

private:
  /// What the analysis reported about the annotations of a function.
  struct AnnotationReports {
    /// The parameters it reports escaping despite `noescape`.
    llvm::DenseSet<const ParmVarDecl *> NoEscapeViolations;
    /// The parameters (or methods, for the implicit object parameter) whose
    /// `lifetimebound` it could not verify.
    llvm::DenseSet<const Decl *> LifetimeBoundViolations;
    /// Whether it suggests `lifetimebound` for something the function
    /// returns, or reports it returning the address of local storage.
    bool ReturnsUnannotated = false;
  };

  /// \returns whether Sema runs the analysis on \p FD.
  bool semaAnalyzes(const FunctionDecl &FD) const;

  /// \returns what the analysis reports about the annotations of \p FD,
  /// running it if findProven did not; none if it does not run.
  const std::optional<AnnotationReports> &
  getAnnotationReports(const FunctionDecl &FD);

  ASTContext &Ctx;
  llvm::DenseMap<const FunctionDecl *, LifetimeProofs> Proven;
  /// What the analysis reports about annotations, for each function it ran
  /// on or could not run on (none then).
  llvm::DenseMap<const FunctionDecl *, std::optional<AnnotationReports>>
      Annotations;
};

} // namespace ssaf
} // namespace clang

#endif // LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORELIFETIME_H
