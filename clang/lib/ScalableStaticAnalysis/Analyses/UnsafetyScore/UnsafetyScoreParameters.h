//===- UnsafetyScoreParameters.h --------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Finds which parameters of a function the value of a pointer expression in
// it (or the object a glvalue designates) depends on, so that the caller-only
// obligations about it (the lifetime and bounds of what it points to, the
// type a cast assumes, the active member of a union) can be exported to the
// callers.
//
// The analysis is flow-insensitive and syntactic: a variable has every value
// it is ever initialized or assigned with. Running the lifetime safety
// analysis (whose placeholder loans stand for the parameters) on every
// function was measured to cost about as much as the extraction itself, and
// its loan sets drop the values it does not model, so they cannot tell that
// a value merely depends on a parameter; that is what decides, conservatively,
// to charge an obligation at every call rather than once in the body.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREPARAMETERS_H
#define LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREPARAMETERS_H

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallBitVector.h"
#include "llvm/ADT/SmallVector.h"
#include <memory>
#include <optional>

namespace clang {
class CallExpr;
class Expr;
class FunctionDecl;
class FunctionProtoType;
class Stmt;
class VarDecl;

namespace ssaf {

class SmartPointerKnowledge;

/// What the value of an expression depends on, as far as the parameters of
/// the function are concerned. A lattice, from Bottom (no value) up.
struct ParameterOrigin {
  enum Kind : uint8_t {
    /// No value: a variable that is never given one (or, while the values
    /// are computed, not yet).
    Bottom,
    /// Only constants: a null pointer, static storage, a value computed
    /// from no variable (`4`, `sizeof(int)`), and a variable only given
    /// such values. It adds nothing to what it is joined with.
    Constant,
    /// Nothing the caller provides.
    Independent,
    /// Every value the caller provides is that of one parameter, as the
    /// caller passed it, possibly offset by pointer arithmetic, copied, or
    /// chosen by a conditional: what the caller knows about the argument
    /// (whether a pointer is null, whether it dangles) holds for the value,
    /// but for the values of the function's own it may also be (Local). For a
    /// reference parameter, which is never rebound, the object it
    /// designates is the one the caller passed, as for a local reference
    /// bound to exactly such an object (`Base &self = *this;`). In a method,
    /// the implicit object parameter (`this`) is numbered after the others.
    /// The value of a view (a class annotated `[[gsl::Pointer]]`) is what it
    /// views: a view parameter that is only copied or given to const member
    /// functions (of a class without mutable fields), a copy of it, and a
    /// view of the library constructed from a pointer are that parameter's
    /// (or pointer's). A field of a parameter (`b.p` for `Box b`), or of
    /// `this`, is Derived, as is what a reference field designates. What a
    /// call returns, taking it to borrow only from its arguments for
    /// `lifetimebound` parameters (or its object, for a method so declared),
    /// is the parameter those arguments all are.
    Exact,
    /// Some value is computed from parameters (or, in a lambda, from its
    /// captures) in another way, e.g. loaded through them, or chosen among
    /// several of them: what the caller knows does not decide it, but the
    /// caller provides it.
    Derived,
  };
  Kind K = Bottom;
  /// The parameters it depends on: one for Exact.
  llvm::SmallBitVector Params;
  /// Whether it depends on the captures of the lambda the function is the
  /// call operator of.
  bool Closure = false;
  /// For Exact and Derived, whether a value may also be one of the
  /// function's own, which the caller does not provide: what `new` or a call
  /// given none of the parameters returns (what a call given one returns is
  /// taken to be reached through it, an approximation), the address of a
  /// local. A Constant (a null pointer, static storage such as a string
  /// literal or `"abc"_s`, which nothing ends) is no value of its own; but
  /// what a call given only Constants returns (`get(n)` for `unsigned n =
  /// 4;`, as `get(4)`) is: a variable given only Constants is not the
  /// caller's.
  bool Local = false;
  /// For Exact, whether a value may be the address (or the object) of a
  /// part of what the parameter points to or designates rather than the
  /// whole: a field (`&m_x`, `m_array`, `p->field` as an object), or what a
  /// `lifetimebound` accessor of `this` returns (but of a view, or a pointer
  /// to the object's class). For
  /// `this`, a part of the object is storage of its own, whose casts are
  /// not up to the callers (only a downcast of the whole is).
  bool Part = false;

  static ParameterOrigin independent() { return {Independent, {}, false}; }
  static ParameterOrigin exact(unsigned Param, unsigned NumParams);
  static ParameterOrigin closure() { return {Derived, {}, true}; }

  void join(const ParameterOrigin &Other);
  /// Makes an Exact origin Derived: the value may have changed in a way that
  /// is not seen.
  void downgrade();

  /// \returns the one parameter it depends on, if there is one.
  std::optional<unsigned> getParam() const;

  bool dependsOnCaller() const { return K == Exact || K == Derived; }

  bool operator==(const ParameterOrigin &Other) const {
    return K == Other.K && Params == Other.Params && Closure == Other.Closure &&
           Local == Other.Local && Part == Other.Part;
  }
};

/// The origins of the values in the body of a function.
class ParameterOrigins {
public:
  /// Analyzes \p FD, which may be null for code that is not in a function.
  /// \p Config tells the allocators of the project (isFreshAllocation).
  explicit ParameterOrigins(const FunctionDecl *FD,
                            const SmartPointerKnowledge *Config = nullptr);
  ~ParameterOrigins();
  ParameterOrigins(ParameterOrigins &&);

  /// \returns the origin of the value of the expression \p E.
  ParameterOrigin trace(const Expr *E) const;

  /// \returns the origin of the object the glvalue \p E designates: of the
  /// pointer it is reached through, if any.
  ParameterOrigin traceObject(const Expr *E) const;

private:
  class Impl;
  std::unique_ptr<Impl> I;
};

/// \returns whether \p FD is `std::move`, `std::forward` or a function like
/// them (`WTF::move`), which return a reference to their argument.
bool isReferenceCast(const FunctionDecl *FD);

/// Notes in \p Unaliased the children of \p S whose result, if it is a
/// glvalue, is only loaded or discarded, so it is not made to designate
/// anything else: the operand of an lvalue-to-rvalue conversion, of a cast to
/// `void`, the expressions that are statements of their own, the left-hand
/// side of a comma. A scan seeing every parent before its children (as a
/// RecursiveASTVisitor does) calls it for each statement; an assignment or
/// an increment that is in \p Unaliased then does not alias the variable it
/// changes, as `&(p = q)` or `int *&r = ++p;` do.
void noteUnaliasedResults(const Stmt *S,
                          llvm::DenseSet<const Expr *> &Unaliased);

/// \returns the type of the function \p Call calls, through a pointer, a
/// block, a member pointer or a bound member function, or of its direct
/// callee.
const FunctionProtoType *getCalleePrototype(const CallExpr *Call);

} // namespace ssaf
} // namespace clang

#endif // LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREPARAMETERS_H
