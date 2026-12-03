//===- UnsafetyScore.h ------------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The UnsafetyScore summary records, for every contributor (function, global
// variable or record), the operations whose behavior may be undefined. Each
// such operation creates one obligation per way it may go wrong: `*p` may
// dereference a null pointer and may dereference a dangling one, so it creates
// a Null and a Lifetime obligation. The score of a project is the number of
// obligations that nothing proves to hold.
//
// Obligations are keyed by the file location of the operation and the macro
// expansions it comes from (Obligation::Expansion), so the same operation seen
// in several translation units (e.g. an inline function in a header) can be
// counted once after linking, while each expansion of a macro counts.
//
// The score must not drop when code is moved into a helper function: wrapping
// `*p` in `T &deref(T *p) { return *p; }` must not hide the dereference. Each
// obligation is charged where it can be fixed:
//  - Callee-checkable obligations (Null, Overflow, DivByZero, Shift,
//    Conversion, Precondition) are about values the function can check
//    itself, whatever its callers pass: one check in `deref` fixes every
//    call. They are charged once in the body, never exported, so
//    `deref(p) + deref(q)` costs one Null obligation. A parameter declared
//    non-null (`T *_Nonnull p`, `__attribute__((nonnull))`) moves the Null
//    obligation of dereferencing it to the callers: each conversion of a
//    value to a pointer declared non-null (an argument, an initialization,
//    an assignment, a return, a cast) is a Null obligation of the code that
//    converts it, and dereferencing a pointer declared non-null is none (see
//    UnsafetyScoreNullability.h for what is trusted). Another translation
//    unit may see the declaration without `_Nonnull` and convert nothing:
//    each contributor records how it sees the declarations with external
//    linkage it uses (UnsafetyScoreEntitySummary::Views), what relies on
//    one says so (Obligation::Assumes), and the whole-program step charges
//    what relies on a declaration that translation units see differently
//    (see NullabilityView).
//  - Caller-only obligations (isCallerOnly: Lifetime, Bounds, Cast, Union)
//    are about what only the caller knows: whether the object a parameter
//    points to is alive, how large its buffer is, what type the object it
//    passes really has, which member of a union it passes is active. One
//    whose operand depends on what the callers provide (a parameter, or a
//    capture of a lambda), and that nothing in the function decides, is
//    exported: it is not counted in the body, but charged at each call of
//    the function, unless the call decides it for the argument it passes.
//    When in doubt, it is exported rather than charged once in the body:
//    charging every call costs at least as much as the body (which is
//    charged instead when there is no known call). A Cast or Union
//    obligation about the object a method is called on (`this`) is exported
//    too (ImplicitObjectParam), and charged where the call names the object;
//    `this` is otherwise assumed valid in the body, its Lifetime being
//    charged where the call names the object, as the dereference in
//    `p->f()`.
// The summary records what each call knows about its arguments for that
// (CallSite), and the functions that may be called where no call shows it
// (AddressTaken). Whether code outside the link unit may call a function is
// recorded in its FunctionDefinition, and virtual calls are resolved with the
// VirtualMethod summaries.
//
// Deduplication: an obligation seen in several translation units (an inline
// function, a template instantiated with the same arguments) is deduplicated
// by (file, line, column, expansion, ordinal, category), keeping the worst
// verdict (mergeVerdict). An exported obligation must not be merged that way
// with one charged in a body: its charges are the calls. The same call seen
// in several translation units is likewise charged once. The summaries that
// translation units give for one entity with external linkage are merged
// when linking (mergeSummaries), so the result does not depend on the link
// order.
//
// Objective-C message sends are not recorded as calls; methods are not
// contributors whose obligations are exported.
//
// Owner invariants: a class annotated `[[gsl::Owner]]` or
// `SWIFT_SELF_CONTAINED` (`__attribute__((swift_attr("import_owned")))`,
// which API notes may add too) says that it owns what its pointer fields
// point to. Only the class itself is asked, as the instantiations of a
// template so annotated are: an explicit or partial specialization says
// nothing unless annotated itself. Its member functions are trusted to keep
// them valid between calls: the Null and Lifetime obligations of
// dereferencing `this->p` (or `p`, `(*this).p`), for a pointer field p the
// class itself declares (`*p`, `p->m`, `p->*m`, `p->f()`), are discharged
// (Mechanism::OwnerInvariant) in its non-static member functions, and the
// obligation names the class (Obligation::Trusts) so that reports list what
// each class is credited. Deliberately narrow, as anyone may annotate a
// class:
//  - not in constructors and destructors, where the fields may not be
//    initialized yet or already released, nor in coroutines, lambdas or
//    blocks, which may run after the object is gone, nor in the member
//    functions of derived classes, nor for fields of other objects
//    (`other.p`), parameters, locals or globals;
//  - not for a class of a system header (whose member functions the scored
//    code may define out of line), nor for one no summary locates (the
//    whole-program analysis then decides nothing), so that each class
//    credited is listed by name and place;
//  - nor for what indexing (`p[i]`) or arithmetic (`*(p + 1)`) computes
//    from the field, which may leave what the class owns: neither their
//    Bounds obligations nor the Null and Lifetime obligations of
//    dereferencing the result are discharged; Cast and Union obligations
//    never are.
// What a class does with its pointers (a moved-from object holding null, a
// pointer assigned from anything) is part of what it is trusted for; what
// proves an obligation otherwise (a null check, the lifetime analysis) is
// preferred. A Null obligation decided by what declarations say
// (DeclaredNonNull, relying on Obligation::Assumes) keeps no owner invariant
// to fall back on: if translation units see those declarations differently,
// it is unsafe rather than trusting the class.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORE_H
#define LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORE_H

#include "clang/ScalableStaticAnalysis/Core/Model/EntityId.h"
#include "clang/ScalableStaticAnalysis/Core/Model/SummaryName.h"
#include "clang/ScalableStaticAnalysis/Core/TUSummary/EntitySummary.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/StringRef.h"
#include <cstdint>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

namespace clang::ssaf {

/// A way an operation may have undefined behavior.
enum class ObligationCategory : uint8_t {
  /// Dereferencing a pointer that may be null.
  Null,
  /// Dereferencing a pointer that may dangle.
  Lifetime,
  /// Pointer arithmetic or indexing that may leave the bounds of an object.
  Bounds,
  /// Signed integer arithmetic that may overflow.
  Overflow,
  /// Integer division or remainder by a value that may be zero.
  DivByZero,
  /// A shift whose amount may be negative or not less than the bit width.
  Shift,
  /// A cast the type system does not check.
  Cast,
  /// A floating-point to integer conversion whose value may not fit.
  Conversion,
  /// A library operation whose other precondition may not hold, e.g.
  /// accessing the value of an empty `std::optional`.
  Precondition,
  /// Reading a member of a union that may not be its active member (in C,
  /// where reading another member reinterprets its bytes, only a member
  /// that may have a trap representation, e.g. a pointer).
  Union,
};

/// \returns whether only the caller can guarantee obligations of category
/// \p C about what it passes (the lifetime and bounds of what a pointer
/// points to, the type of an object, the active member of a union), so that
/// those that depend on a parameter are exported to the calls. The others
/// can be checked by the function itself and are charged in its body.
bool isCallerOnly(ObligationCategory C);

/// The parameter index (Obligation::Param, CallArgument) of the implicit
/// object parameter of a method: the object it is called on, `this`. Only
/// Cast and Union obligations are exported for it (isExportedForObject).
constexpr unsigned ImplicitObjectParam = ~0u;

/// \returns whether obligations of category \p C about `this` are exported
/// for the implicit object parameter: what type the object really has and
/// which member of a union in it is active is up to the code naming it. The
/// lifetime of `this` is charged where the call names the object, as the
/// dereference in `p->f()`, and its bounds are those of its type.
bool isExportedForObject(ObligationCategory C);

/// What is known about whether an obligation holds.
enum class Verdict : uint8_t {
  /// Nothing shows that the obligation holds.
  Unsafe,
  /// The obligation is shown to hold.
  Discharged,
  /// Violating the obligation stops the program, so it has no undefined
  /// behavior.
  Trapped,
  /// Nothing shows that the obligation holds, and the developer suppressed
  /// the warning that would say so. It counts as unsafe.
  Suppressed,
  /// Nothing in the function shows that the obligation holds, and whether it
  /// does is up to the callers, which are charged instead (see
  /// Mechanism::Exported).
  Exported,
};

/// What decided the verdict of an obligation.
enum class Mechanism : uint8_t {
  /// Nothing did: the obligation is unsafe.
  None,
  /// The pointer is non-null on every path reaching the dereference (or the
  /// conversion to a pointer declared non-null).
  KnownNonNull,
  /// The pointer nullability model of the dataflow framework proves the
  /// pointer non-null where it is converted to a pointer declared non-null.
  /// It only analyzes functions without loops, within a budget.
  FlowNullability,
  /// The pointer is declared non-null, and every conversion to it is charged
  /// (see UnsafetyScoreNullability.h), provided every translation unit sees
  /// the declarations of Obligation::Assumes declared non-null too. Only
  /// recorded with them: what relies on declarations no other translation
  /// unit sees is not charged at all.
  DeclaredNonNull,
  /// The index is a constant within the bounds of the array.
  ConstantIndex,
  /// A sanitizer that cannot recover checks the operation.
  Sanitizer,
  /// -ftrapv checks the signed arithmetic.
  Trapv,
  /// The hardened standard library checks the precondition.
  Hardening,
  /// -Wunsafe-buffer-usage would warn about the operation, but it is in a
  /// `#pragma clang unsafe_buffer_usage begin/end` region.
  SafeBuffersOptOut,
  /// The lifetime safety analysis (-Wlifetime-safety), which would warn about
  /// a violation, shows that the pointer only holds addresses of local
  /// storage that has not ended.
  LifetimeSafety,
  /// WebKit's rules for raw pointers and references to ref-counted objects,
  /// which the WebKit "Uncounted" static analyzer checkers enforce, keep the
  /// object alive. Conditional: the checkers run in a separate build, and
  /// files with known violations are excluded by expectations files.
  WebKitRefCounted,
  /// Likewise for CheckedPtr-capable objects and the "Unchecked" checkers. A
  /// CheckedPtr does not keep its object alive: WebKit's CanMakeCheckedPtr
  /// stops the program (or, in its zombie mode, keeps the memory from being
  /// reused) when an object is destroyed while CheckedPtrs to it exist, so
  /// the violation is trapped rather than proven impossible.
  WebKitChecked,
  /// The pointer is a pointer field of the object a member function of a
  /// class annotated as owning what its pointer fields point to
  /// (`[[gsl::Owner]]`, or Swift's `SWIFT_SELF_CONTAINED`) is called on: the
  /// class is trusted to keep them valid, as an annotation is (the obligation
  /// names it, Obligation::Trusts). Only the Null and Lifetime obligations of
  /// dereferencing `this->p` itself, for a field p the class itself
  /// declares, in its own non-static member functions other than its
  /// constructors and destructor, are so decided (see the file comment).
  OwnerInvariant,
  /// The obligation is charged at the calls of the function instead, as its
  /// Obligation::Export says. It is charged in the body instead when the
  /// callers of the function cannot all be known.
  Exported,
};

/// How an exported obligation is charged at the calls of the function. Only
/// caller-only obligations (isCallerOnly) are exported.
enum class ExportKind : uint8_t {
  /// A Lifetime obligation of a dereference (`*p`, `p->m`, `p[i]`, `p->*m`),
  /// a Bounds obligation of indexing or of arithmetic (`p[i]`, `p + i`), a
  /// Cast obligation of a cast of a pointer (`static_cast<T *>(p)`), or a
  /// Union obligation of reading a member of a union it points to
  /// (`p->m`), of a pointer whose every value is that of the parameter
  /// Obligation::Param as the caller passed it (possibly copied, offset or
  /// chosen by a conditional; see ParameterOrigin). A call is charged it
  /// unless what the call knows about the argument decides it
  /// (CallArgument; only Lifetime obligations can be decided so far), or it
  /// forwards it to a parameter of the caller.
  Argument,
  /// Likewise, but what the call knows about the argument does not decide
  /// it: the operand is computed from the parameter in another way (loaded
  /// through it, converted from an integer, a union passed by value, say),
  /// or from several parameters or the captures of the lambda
  /// (Obligation::Params), or, for a Lifetime obligation, the function is a
  /// coroutine or may end the object before the dereference. A call is
  /// charged it unless it forwards (one of) what it depends on.
  Opaque,
  /// A Bounds obligation, without a parameter, of a function annotated
  /// `[[clang::unsafe_buffer_usage]]`. The attribute is the contract that
  /// callers check the bounds: each call is charged one Bounds obligation
  /// by the Safe Buffers model already, which stands for all of them
  /// (CallSite::ContractOrdinal), so they are not charged again at calls.
  Contract,
};

llvm::StringRef toString(ExportKind K);
std::optional<ExportKind> exportKindFromString(llvm::StringRef Name);

/// \returns the verdict that \p M decides.
Verdict getVerdict(Mechanism M);

/// The conditional mechanisms: their checkers run in a separate build.
inline constexpr Mechanism ConditionalMechanisms[] = {
    Mechanism::WebKitRefCounted, Mechanism::WebKitChecked};

/// \returns whether \p M is conditional: whether it is in force cannot be
/// known when the summary is extracted, e.g. because it is a checker that runs
/// in a separate build, so it decides verdicts only through
/// Obligation::Conditional, once a report knows whether it is in force.
bool isConditional(Mechanism M);

/// \returns the stable name of the enumerator used in serialized summaries
/// and reports.
llvm::StringRef toString(ObligationCategory C);
llvm::StringRef toString(Verdict V);
llvm::StringRef toString(Mechanism M);

/// \returns the enumerator named \p Name, or std::nullopt if there is none.
std::optional<ObligationCategory> categoryFromString(llvm::StringRef Name);
std::optional<Mechanism> mechanismFromString(llvm::StringRef Name);

/// What a conditional mechanism decides about an obligation if it is in force.
struct ConditionalVerdict {
  Mechanism By;
  /// The developer suppressed the warning that \c By would give about the
  /// operation, so the obligation is suppressed rather than decided by it.
  bool Suppressed = false;

  Verdict getVerdict() const {
    return Suppressed ? Verdict::Suppressed : ssaf::getVerdict(By);
  }

  bool operator==(const ConditionalVerdict &Other) const {
    return By == Other.By && Suppressed == Other.Suppressed;
  }
};

/// One obligation: a category at the location of an operation.
struct Obligation {
  ObligationCategory Category;
  /// Index into UnsafetyScoreEntitySummary::Files.
  unsigned File;
  unsigned Line;
  unsigned Column;
  /// Distinguishes obligations of the same category at the same location
  /// within one contributor, e.g. the two dereferences of `MACRO(p)` where
  /// `#define MACRO(x) (*x + *x)`. Assigned in traversal order, so it is
  /// stable across translation units that see the same code.
  unsigned Ordinal = 0;
  /// The mechanism that decides the verdict whatever the configuration of
  /// the report. Never a conditional mechanism.
  Mechanism By = Mechanism::None;
  /// What conditional mechanisms would decide if they were in force, at
  /// most one entry per mechanism, sorted by mechanism. Only consulted when
  /// \c By is None.
  std::vector<ConditionalVerdict> Conditional = {};
  /// How an exported obligation is charged at the calls.
  ExportKind Export = ExportKind::Argument;
  /// The index of the parameter of the function on which an exported
  /// obligation depends: always one for Argument, never one for Contract,
  /// and for Opaque, unless it depends on several or on lambda captures.
  /// ImplicitObjectParam for a Cast or Union obligation about `this`.
  std::optional<unsigned> Param = std::nullopt;
  /// For an Opaque export without a Param, the parameters it depends on,
  /// sorted, ImplicitObjectParam standing for `this` or the captures of a
  /// lambda: a call that forwards none of them is charged it. Empty
  /// otherwise.
  std::vector<unsigned> Params = {};
  /// Identifies the chain of macro expansions the operation comes from (see
  /// getExpansionKey), 0 if it is not in a macro. With the location and the
  /// ordinal, it makes the key of an obligation: the same in every
  /// translation unit that sees the same code, different for each expansion
  /// of a macro (e.g. functions defined by `FOR_EACH(DEFINE)`).
  uint64_t Expansion = 0;
  /// For a Null obligation decided by what declarations say (\c By is
  /// DeclaredNonNull, or what decided it relied on a value they declare
  /// non-null), the declarations with external linkage it relies on, as
  /// entities, sorted and unique: a function (for its return, or a
  /// parameter, which is listed too), a variable or a field. The verdict
  /// holds only if every translation unit sees each of them the same way
  /// (see NullabilityView); otherwise the obligation is unsafe.
  std::vector<EntityId> Assumes = {};
  /// For an obligation decided by trusting what an annotation says (\c By is
  /// OwnerInvariant), the entity annotated: the owner class. Reports list
  /// what each such entity is credited, for reviewers to audit, and may
  /// later withdraw the credit of those whose annotation nothing checks.
  std::optional<EntityId> Trusts = std::nullopt;

  /// \returns the verdict when no conditional mechanism is in force.
  Verdict getVerdict() const { return ssaf::getVerdict(By); }

  /// \returns the verdict when the conditional mechanisms for which
  /// \p InForce returns true are in force: the most favorable of what they
  /// decide, so one mechanism that discharges the obligation is enough.
  Verdict getVerdict(llvm::function_ref<bool(Mechanism)> InForce) const;

  /// Records what the conditional mechanism \p M, not yet recorded,
  /// decides, keeping \c Conditional sorted.
  void addConditional(Mechanism M, bool Suppressed);

  bool operator==(const Obligation &Other) const {
    return std::tie(Category, File, Line, Column, Ordinal, By, Conditional,
                    Export, Param, Params, Expansion, Assumes, Trusts) ==
           std::tie(Other.Category, Other.File, Other.Line, Other.Column,
                    Other.Ordinal, Other.By, Other.Conditional, Other.Export,
                    Other.Param, Other.Params, Other.Expansion, Other.Assumes,
                    Other.Trusts);
  }
};

/// How a call reaches its callee. Unlike the CallGraph summary, which calls
/// every call of a virtual function virtual, a call that names its callee
/// with a qualified name, or that clang devirtualizes (the object's dynamic
/// type is known, or the method or class is final), is Direct.
enum class CallKind : uint8_t {
  /// A call of a function, or of a member function that is not virtual or
  /// that the call names with a qualified name or devirtualizes.
  Direct,
  /// A call of a virtual member function that may reach any of its
  /// overriders, found from the VirtualMethod summaries.
  Virtual,
  /// As Direct, for an overloaded operator written as an operator (`a + b`,
  /// `f(x)` for an object `f`): its location is that of the operator, so
  /// that template code has the same keys whichever operator it calls.
  Operator,
  /// As Direct, for the constructor of a construction (an inheriting
  /// constructor stands for the constructor it inherits). The calls an
  /// implicit constructor makes are recorded at the construction instead.
  Constructor,
  /// A call through a pointer to a function or to a member function, a
  /// block, or a type-erased callable (`std::function` and the like): the
  /// callee is not known.
  Indirect,
};

llvm::StringRef toString(CallKind K);
std::optional<CallKind> callKindFromString(llvm::StringRef Name);

/// What a call knows about one of its arguments, which decides the
/// obligations the callee exports for the parameter it initializes. An
/// exported obligation of category C for parameter k is, at a call:
///  - for an Argument export, decided by what the argument for k decides
///    about C (Lifetime and Conditional; nothing decides Bounds, Cast or
///    Union), if anything;
///  - otherwise, exported by the caller for its own parameter, if the
///    argument forwards it (Forwards), as an Opaque export if it was one;
///  - otherwise, charged at the call.
/// An argument about which nothing is known is not recorded. What is known
/// is known where the call is made: once the callee runs, it is the callee's
/// obligations that say what it does with the argument.
///
/// Whether the argument is null decides no exported obligation (the callee
/// checks for null itself); it says, for an indirect call, whether the outer
/// level of indirection of the argument is valid (Unprotected).
///
/// A cast the callee exports is not decided at calls: that the argument's
/// static type is already the target type, or that it is the address of an
/// object of that type, would decide it, but an exported cast does not
/// record its target type, and the argument may still be converted on the
/// way (to `void *`, say). Likewise, nothing at a call tells which member of
/// a union is active.
///
/// For a parameter that is a reference to a pointer (`T *&`, `T *&&`,
/// `T *const &`, as forwarding functions take them), what is known is about
/// the pointer the argument designates.
struct CallArgument {
  /// The index of the parameter of the callee (of the type of the callee, for
  /// an indirect call) that the argument initializes, or ImplicitObjectParam
  /// for the object a method is called on (or the base or member a
  /// constructor initializer constructs), which is only recorded when it
  /// forwards the caller's own.
  unsigned Param;
  /// What is known about whether the argument is null: KnownNonNull, or
  /// Sanitizer when the parameter is declared non-null and passing null
  /// stops the program. It decides no exported obligation.
  Mechanism Null = Mechanism::None;
  /// What decides the Lifetime obligations: LifetimeSafety when every value
  /// the argument may have is the address of an object of the caller's own
  /// automatic storage that has not ended.
  Mechanism Lifetime = Mechanism::None;
  /// What conditional mechanisms would decide about the Lifetime
  /// obligations, as Obligation::Conditional. Only consulted when
  /// \c Lifetime is None. They are in force where they are in force for the
  /// file of the call, not of the obligations.
  std::vector<ConditionalVerdict> Conditional = {};
  /// The index of the caller's own parameter whose value the argument has
  /// exactly (as for ExportKind::Argument): an obligation the call does not
  /// decide is exported by the caller for it. Never set for an indirect call,
  /// whose callee exports nothing known.
  std::optional<unsigned> Forwards = std::nullopt;
  /// For an indirect call, whose callee's obligations are not known: how many
  /// levels of indirection of the argument the call does not show to be
  /// valid. They are its pointers, references and views (gsl::Pointer
  /// types), and those of the fields of a class it holds by value (including
  /// bases and nested classes held by value, not what a pointer or view
  /// points to). The outer level is valid when the call decides both its Null
  /// (references are never null) and Lifetime obligations; the others never
  /// are. EntityPointerLevel describes entities, not types, so it is not
  /// used here.
  unsigned Unprotected = 0;

  void addConditional(Mechanism M, bool Suppressed);

  bool operator==(const CallArgument &Other) const {
    return std::tie(Param, Null, Lifetime, Conditional, Forwards,
                    Unprotected) == std::tie(Other.Param, Other.Null,
                                             Other.Lifetime, Other.Conditional,
                                             Other.Forwards, Other.Unprotected);
  }
};

/// A call made by a contributor.
struct CallSite {
  CallKind Kind;
  /// The function called: for a virtual call, the one the call names. None
  /// for an indirect call.
  std::optional<EntityId> Callee;
  /// Where the call is, as for Obligation: an index into
  /// UnsafetyScoreEntitySummary::Files, and the location of the operation
  /// (the operator of an overloaded operator, the name of a member function).
  unsigned File;
  unsigned Line;
  unsigned Column;
  /// Distinguishes calls at the same location within one contributor.
  unsigned Ordinal = 0;
  /// For a call of a function annotated `[[clang::unsafe_buffer_usage]]`, the
  /// ordinal of the Bounds obligation, at the location of the call, that the
  /// Safe Buffers model charges for the call. It is the charge of the call
  /// for the Contract exports of the callee, which the call is not charged
  /// again. A location and an ordinal stay valid when obligations are
  /// deduplicated.
  std::optional<unsigned> ContractOrdinal = std::nullopt;
  /// The arguments about which something is known, sorted by parameter.
  std::vector<CallArgument> Arguments = {};
  /// As Obligation::Expansion.
  uint64_t Expansion = 0;

  bool operator==(const CallSite &Other) const {
    return std::tie(Kind, Callee, File, Line, Column, Ordinal, ContractOrdinal,
                    Arguments, Expansion) ==
           std::tie(Other.Kind, Other.Callee, Other.File, Other.Line,
                    Other.Column, Other.Ordinal, Other.ContractOrdinal,
                    Other.Arguments, Other.Expansion);
  }
};

/// Who may call a function, as far as its linkage says.
enum class FunctionVisibility : uint8_t {
  /// Only its translation unit: internal linkage, or no linkage (a lambda).
  Internal,
  /// Code outside the link unit may call it, but has a copy of its own: an
  /// inline function or an implicit template instantiation, which is emitted
  /// where it is used (GVA_DiscardableODR, GVA_AvailableExternally).
  Discardable,
  /// Code outside the link unit may call this very definition: it is an API
  /// of the link unit.
  External,
};

llvm::StringRef toString(FunctionVisibility V);
std::optional<FunctionVisibility> visibilityFromString(llvm::StringRef Name);

/// The definition of a function contributor.
struct FunctionDefinition {
  /// Where the function is defined (the location of its name), as for
  /// Obligation. It identifies the function the same way in every
  /// translation unit, so that the copies of a function with internal linkage
  /// in a header are charged once.
  unsigned File = 0;
  unsigned Line = 0;
  unsigned Column = 0;
  uint64_t Expansion = 0;
  FunctionVisibility Vis = FunctionVisibility::External;
  /// Whether it is a virtual method. Its summary is kept even if it has no
  /// obligation, so that a whole-program step knows that the override family
  /// has a definition.
  bool Virtual = false;
  /// The parameters declared non-null that the body relies on where code
  /// outside the link unit may call it, sorted: no conversion of what such a
  /// call passes is charged, so a report that treats the exported API as
  /// open charges a Null obligation for each of them at the definition.
  std::vector<unsigned> TrustedParams = {};

  bool operator==(const FunctionDefinition &Other) const {
    return std::tie(File, Line, Column, Expansion, Vis, Virtual,
                    TrustedParams) ==
           std::tie(Other.File, Other.Line, Other.Column, Other.Expansion,
                    Other.Vis, Other.Virtual, Other.TrustedParams);
  }
};

/// Where a declaration is, as an obligation is located: an index into
/// UnsafetyScoreEntitySummary::Files, its line, column and expansion.
struct DeclarationLocation {
  unsigned File = 0;
  unsigned Line = 0;
  unsigned Column = 0;
  uint64_t Expansion = 0;

  auto asTuple() const { return std::tie(File, Line, Column, Expansion); }
  bool operator==(const DeclarationLocation &O) const {
    return asTuple() == O.asTuple();
  }
  bool operator<(const DeclarationLocation &O) const {
    return asTuple() < O.asTuple();
  }
};

/// How a translation unit sees a declaration with external linkage, as far
/// as `_Nonnull` goes: a function (its result and parameters), a variable or
/// a field. What one translation unit trusts to be non-null because a
/// declaration says so, another one may give null without a conversion the
/// score sees if it sees the declaration differently: at any level, since a
/// pointer to a `_Nonnull` pointer viewed as a pointer to a pointer may store
/// null in it, as converting `int *_Nonnull *` to `int **` may (which is
/// charged within a translation unit). So the whole-program step takes a
/// declaration to be inconsistent if the summaries of the link unit have two
/// views of it with different shapes, or one whose shape joins several (a
/// translation unit sees declarations of it that differ), and then:
///  - every obligation that relies on it (Obligation::Assumes) is unsafe;
///  - one unsafe Null obligation is charged at each place it is declared
///    as a view that declares something non-null sees it (\c At), to the
///    contributors with that view, as the conversion making the alias is
///    charged within a translation unit: a pointer may carry the trusted
///    level from the declaration to where nothing relies on the declaration
///    any more, as `int *_Nonnull *q = &g;` does from `g`. (Merged with an
///    obligation at the same place, as the zero-initialization of a global,
///    it is charged once.)
/// A view that declares nothing non-null is recorded too, as that of a
/// translation unit that only reads the declaration: its shape differs all
/// the same, and an inconsistent declaration is a bug worth charging.
///
/// The shape of a type is written from its outer level in: `*` for a
/// pointer, followed by `!` if it is an object pointer declared `_Nonnull`;
/// `^` for a block pointer, `@` for an Objective-C object pointer, `M` for a
/// member pointer, `&` for a reference and `[` for an array (whatever its
/// bound), each followed by the shape of what it points to, refers to or
/// holds. A function type is `(R;P,P,...)`, R being the shape of its result
/// and each P that of a parameter, with `,...` if it is variadic and with
/// `?` instead of the parameters if it has no prototype (a call converts
/// none of its arguments). Any other type (a class, whose fields have views
/// of their own; an integer) adds nothing. The shape of a function
/// declaration is that of its type, with the types its parameters are
/// declared with and `#` after a parameter (or the result) that the
/// attribute `nonnull` (`returns_nonnull`) declares non-null. The shapes of
/// declarations of one entity that differ within a translation unit are
/// joined, sorted, by `|`. Only views with a pointer, a reference, or a
/// function without prototype are recorded. For example, `int *_Nonnull
/// *f(int *p, int n) __attribute__((nonnull(1)));` is seen as `(**!;*#,)`,
/// `int *_Nonnull arr[4];` as `[*!`, and C's `int f();` as `(;?)`.
struct NullabilityView {
  EntityId Decl;
  std::string Shape;
  /// Where the translation unit declares it (first), if the view declares
  /// something non-null (`!` or `#`) and the place is known.
  std::optional<DeclarationLocation> At = std::nullopt;

  auto asTuple() const { return std::tie(Decl, Shape, At); }
  bool operator==(const NullabilityView &O) const {
    return asTuple() == O.asTuple();
  }
  bool operator<(const NullabilityView &O) const {
    return asTuple() < O.asTuple();
  }
};

struct UnsafetyScoreEntitySummary final : public EntitySummary {
  static constexpr llvm::StringLiteral Name = "UnsafetyScore";

  static SummaryName summaryName() { return SummaryName(Name.str()); }

  SummaryName getSummaryName() const override { return summaryName(); }

  /// The files obligations and calls refer to, by real path when it is
  /// known.
  std::vector<std::string> Files;

  std::vector<Obligation> Obligations;

  /// The calls the contributor makes, in traversal order: only those whose
  /// callee may export obligations, or that are virtual or indirect. A
  /// callee may export obligations if it has a parameter that may carry
  /// what a caller-only obligation depends on (a pointer, a reference, a
  /// class or union, a member pointer, or an integer as wide as a pointer),
  /// is a method or constructor (about the object, ImplicitObjectParam), is
  /// annotated `[[clang::unsafe_buffer_usage]]`, or is the call operator of
  /// a lambda.
  std::vector<CallSite> Calls;

  /// The functions that may export obligations and that may be called where
  /// no call of the contributor shows it, so that their callers cannot all
  /// be known:
  ///  - those it names other than to call them, e.g. to take their address;
  ///  - the call operators of the lambdas it creates other than to call them
  ///    at once, and those of the objects (of classes outside system headers)
  ///    it passes to code in system headers;
  ///  - those called (or named) by the code of system headers it calls, as
  ///    `std::sort` calls a comparator, `std::unordered_map` a user
  ///    specialization of `std::hash`, or an algorithm an operator found by
  ///    argument-dependent lookup.
  ///  - the contributor itself if it is `main`, which the startup of the
  ///    program calls, or overrides a method declared in a system header,
  ///    which system code may call.
  /// The rule is conservative: a lambda stored in a variable and only called
  /// through it is taken to escape. Sorted and unique.
  std::vector<EntityId> AddressTaken;

  /// How the contributor sees the declarations with external linkage it
  /// uses (calls, names, or relies on, Obligation::Assumes) or defines, and
  /// the fields of the classes it has objects of or pointers to (which it
  /// may write without naming them, as `memset` or a copy does), and of
  /// those they hold by value (NullabilityView): those whose shape is
  /// recorded. Unique, sorted when extracted or merged (linking rewrites the
  /// entity ids in place); the copies of a contributor in several
  /// translation units may have several views of one declaration.
  std::vector<NullabilityView> Views;

  /// The declarations the contributor defines, declared `_Nonnull` at some
  /// level, that code outside the link unit may store null in without the
  /// conversion being charged: an exported global variable, the fields of
  /// an exported class (one defined in a header, visible). A report that
  /// treats the exported API as open charges a Null obligation for each, as
  /// for the parameters of FunctionDefinition::TrustedParams. Sorted and
  /// unique.
  std::vector<DeclarationLocation> OpenNonNull;

  /// For a contributor that is a class whose member functions trust it to
  /// keep its pointer fields valid (Mechanism::OwnerInvariant): where it is
  /// defined, for reports to locate what they credit it.
  std::optional<DeclarationLocation> OwnerInvariant;

  /// For a contributor that is a function with a body.
  std::optional<FunctionDefinition> Definition;

  /// The name of the contributor for reports, which match allowlists of
  /// trusted functions and classes against it: its enclosing namespaces,
  /// classes and functions and its own name, separated by "::", without
  /// template arguments, parameters or inline namespaces, so that every
  /// specialization and overload of a function shares it (getReadableName).
  /// Unnamed scopes are "(anonymous namespace)", "(lambda)", "(anonymous)".
  std::string ReadableName;
  /// The file the contributor is declared in (for a function, defined in),
  /// an index into Files.
  std::optional<unsigned> NameFile;
  /// Whether the contributor, or a scope enclosing it, has internal linkage
  /// (a static function, an anonymous namespace): other translation units
  /// may have other entities of the same name, which only NameFile tells
  /// apart.
  bool Internal = false;

  bool empty() const {
    return Obligations.empty() && Calls.empty() && AddressTaken.empty() &&
           Views.empty() && OpenNonNull.empty() && !OwnerInvariant &&
           !(Definition && Definition->Virtual);
  }

  bool operator==(const UnsafetyScoreEntitySummary &Other) const {
    return std::tie(Files, Obligations, Calls, AddressTaken, Views, OpenNonNull,
                    OwnerInvariant, Definition, ReadableName, NameFile,
                    Internal) ==
           std::tie(Other.Files, Other.Obligations, Other.Calls,
                    Other.AddressTaken, Other.Views, Other.OpenNonNull,
                    Other.OwnerInvariant, Other.Definition, Other.ReadableName,
                    Other.NameFile, Other.Internal);
  }
};

/// Merges into the verdict \p By, \p Conditional of a copy of an obligation
/// (the same operation seen in another translation unit or instantiation)
/// that of another copy, keeping the worse. From worst to best: unsafe
/// (nothing decides it; an exported copy counts as unsafe, since its callers
/// decide), suppressed, conditional (only conditional mechanisms decide it,
/// so a configuration may leave it unsafe), trapped, discharged.
///  - Two conditional copies keep the mechanisms both carry, suppressed if
///    either is (conservative: a configuration in which each copy is decided
///    by another mechanism counts it unsafe); if none is left, unsafe.
///  - A suppressed and a conditional copy merge to the conditional
///    mechanisms, suppressed: unsafe unless they are in force, suppressed
///    then.
///  - Otherwise, at equal rank, the smaller mechanism (None before Exported).
/// \returns how favorable the verdict \p By, \p Conditional is in the order of
/// mergeVerdict: the worse copy has the lower rank.
unsigned getMergeRank(Mechanism By,
                      const std::vector<ConditionalVerdict> &Conditional);

void mergeVerdict(Mechanism &By, std::vector<ConditionalVerdict> &Conditional,
                  Mechanism OtherBy,
                  const std::vector<ConditionalVerdict> &OtherConditional);

/// \returns what the merged verdict \p By of two copies of an obligation
/// trusts (Obligation::Trusts), given those of the copies, \p Into decided
/// by \p IntoBy and \p From by \p FromBy: nothing unless \p By is
/// OwnerInvariant, otherwise what a copy so decided trusts, the smaller if
/// both are (the copies of a template's code trust its specializations).
std::optional<EntityId> mergeTrusts(Mechanism By, Mechanism IntoBy,
                                    std::optional<EntityId> Into,
                                    Mechanism FromBy,
                                    std::optional<EntityId> From);

/// Merges \p From into \p Into, two summaries of one entity from different
/// translation units: the union of their obligations and calls, keyed as
/// for deduplication (calls also by callee, since the copies of a call of a
/// function with internal linkage call different entities) and merged with
/// mergeVerdict (calls keep what both copies know about their arguments; an
/// obligation relies on what the copy whose verdict it keeps relies on, on
/// what either does if they have the same, Obligation::Assumes), and of the
/// functions whose address they take, their views of declarations, the
/// declarations open to code outside the link unit and the parameters their
/// definitions rely on. The result is sorted, so it does not depend on the
/// order of the merges.
void mergeSummaries(UnsafetyScoreEntitySummary &Into,
                    const UnsafetyScoreEntitySummary &From);

} // namespace clang::ssaf

#endif // LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORE_H
