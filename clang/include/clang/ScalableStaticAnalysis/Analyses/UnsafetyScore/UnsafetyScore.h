//===- UnsafetyScore.h ------------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The UnsafetyScore summary records, for every contributor (function, global
// variable or record), the operations whose behavior may be undefined: one
// obligation per way each may go wrong (`*p` is a Null and a Lifetime
// obligation), with what decides its verdict. The score of a project is the
// number of obligations nothing proves to hold. The model (what is charged,
// where, and what decides it) is described in
// clang/docs/ScalableStaticAnalysis/user-docs/UnsafetyScoreModel.md; the
// sections named "(model: X)" below refer to it. The invariants the code
// keeps:
//
//  - Outlining invariance: moving code into a helper must not lower the
//    score. Callee-checkable obligations (Null, Overflow, DivByZero, Shift,
//    Conversion, Precondition) are charged once in the body. Caller-only
//    ones (isCallerOnly: Lifetime, Bounds, Cast, Union, Escape) whose operand
//    depends on what the callers provide, and that nothing in the function
//    decides, are exported (Mechanism::Exported, ExportKind) and charged at
//    each call unless what the call knows about its argument (CallArgument)
//    decides them; an argument forwarding a parameter of the caller exports
//    them in turn. A function exports at most one obligation of each slot
//    for a parameter (ExportCounts::capPerSlot), so `*p + *p` outlined costs
//    one per call, as a callee-checkable obligation does, and a call pays at
//    most one of the Argument and Opaque obligations of a category for an
//    argument, unless it decides both; of its own Bounds,
//    Cast and Union obligations, which no call decides, it exports the first
//    for each parameter and charges the others in the body. When in doubt,
//    export (model: Where obligations are charged).
//  - Keys: an obligation is keyed by (file, line, column, macro expansion,
//    ordinal, category), the same in every translation unit seeing the same
//    code, so that copies are counted once with the worst verdict
//    (mergeVerdict). An exported obligation is never merged with one charged
//    in a body: its charges are the calls. Summaries of one entity merge when
//    linking (mergeSummaries) independently of the link order (model:
//    Deduplication).
//  - Only the whole-program step knows what the link unit defines: a call
//    records what each argument passes if its callee may be unknown
//    (CallArgument::IfUnknown), and is charged either that or what a
//    definition it reaches exports, never both (model: Virtual, indirect and
//    unresolved calls).
//  - Everything trusted without a check (owner classes, annotations of code
//    outside the link unit, `lifetimebound`) names what it trusts
//    (Obligation::Trusts, CallArgument::NoEscape, TrustedDeclarations) so
//    that reports list it (model: Annotations, Owner invariants).
//  - System code is decided by the real path of a file under the system
//    roots of the translation unit, recorded once in the summary of its
//    marker entity (TranslationUnitMarkerUSR); it is not scored but modeled
//    where it is used (model: System code, Escapes, Casts in the library).
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORE_H
#define LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORE_H

#include "clang/ScalableStaticAnalysis/Core/Model/EntityId.h"
#include "clang/ScalableStaticAnalysis/Core/Model/SummaryName.h"
#include "clang/ScalableStaticAnalysis/Core/TUSummary/EntitySummary.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/StringRef.h"
#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

namespace clang::ssaf {

/// A way an operation may have undefined behavior.
enum class ObligationCategory : uint8_t {
  /// Dereferencing a pointer that may be null.
  Null,
  /// Dereferencing a pointer that may dangle, or accessing an element
  /// through a view (a class annotated `[[gsl::Pointer]]`: `std::span`,
  /// `std::string_view`, an iterator) whose elements may have ended.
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
  /// Accessing a member of a union that may not be its active member: every
  /// access to a member that is not stored to (by a built-in or trivial
  /// assignment), whatever was stored before (in C, where reading another
  /// member reinterprets its bytes, only a load of a value that may have a
  /// trap representation, e.g. a pointer).
  Union,
  /// Storing a pointer where it outlives the function, or passing it to a
  /// callee that may: what it points to must outlive where it is stored
  /// (model: Escapes). One per store.
  Escape,
};

/// \returns whether only the caller can guarantee obligations of category
/// \p C about what it passes (the lifetime and bounds of what a pointer
/// points to, the type of an object, the active member of a union, the
/// lifetime of what it lets escape), so that those that depend on a
/// parameter are exported to the calls. The others can be checked by the
/// function itself and are charged in its body.
bool isCallerOnly(ObligationCategory C);

/// The parameter index (Obligation::Param, CallArgument) of the implicit
/// object parameter of a method: the object it is called on, `this`. The
/// Cast obligations of downcasting it are exported for it
/// (isExportedForObject), and the stores into it (ExportKind::Into); so are
/// the Lifetime obligations of the elements a const member function of a
/// view accesses through it (model: Views), and the Opaque exports that
/// depend on the captures of a lambda.
constexpr unsigned ImplicitObjectParam = ~0u;

/// \returns whether obligations of category \p C about `this` may be
/// exported for the implicit object parameter: what type the object really
/// has is up to the code naming it, so a downcast of `this` itself (as in a
/// CRTP base) is exported; any other cast of what is reached through `this`
/// is charged once in the body, as are the reads of a union in it. The
/// lifetime of `this` is charged where the call names the object, as the
/// dereference in `p->f()`, and its bounds are those of its type. Storing
/// `this` where it outlives the function is charged in the body, as storing
/// the address of any object is; storing into `this` is an Into export.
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
  /// The divisor, a local variable or parameter, is nonzero on every path
  /// reaching the division (or remainder): it was compared against zero, or
  /// divided by, and nothing since changed it.
  KnownNonZero,
  /// The index is a constant within the bounds of the array.
  ConstantIndex,
  /// A sanitizer that cannot recover checks the operation.
  Sanitizer,
  /// -ftrapv checks the signed arithmetic.
  Trapv,
  /// The hardened standard library checks the precondition.
  Hardening,
  /// The lifetime safety analysis (-Wlifetime-safety) runs on the function,
  /// reports nothing in it, and the pointer only holds loans of local (or
  /// static) storage, whose end it would warn about (see
  /// UnsafetyScoreLifetime.h).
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
  /// Likewise for objects WebKit keeps alive with RetainPtr (or OSObjectPtr)
  /// and the "Unretained" checkers: Core Foundation types, and Objective-C
  /// objects in code without ARC (under ARC, Mechanism::ObjCArc decides
  /// those). Decides the Lifetime obligations of dereferences (`p->ivar`)
  /// and of arguments, as WebKitRefCounted does.
  WebKitRetained,
  /// The pointer (or view) only holds loans, as the lifetime safety analysis
  /// computes them where it is used, of a live `WTF::Borrow` of an object
  /// implementing WebKit's CanBorrow protocol (a local variable, or a
  /// temporary as in `use(borrow(x)->span())`): the object crashes
  /// (`RELEASE_ASSERT`) rather than reallocating or freeing what it owns
  /// while it is borrowed, so the violation is trapped. A check at run time,
  /// not a checker: not conditional. Decides Lifetime obligations of
  /// dereferences and of arguments, whatever the callee, in a function the
  /// lifetime safety analysis reports nothing in (see
  /// UnsafetyScoreLifetime.h).
  WebKitBorrow,
  /// Automatic reference counting (`-fobjc-arc`) keeps the Objective-C
  /// object (or block) alive: the pointer is a value ARC retains (one in
  /// `__strong` storage, the default, or `__autoreleasing`, or the result of
  /// a call or message), or `__weak` storage, which becomes nil rather than
  /// dangling. Decides the Lifetime obligations of dereferencing it
  /// (`p->ivar`) and of passing it (CallArgument::Lifetime), and the Escape
  /// obligation of storing an object pointer anywhere but in
  /// `__unsafe_unretained` storage, which retains it. Not a pointer read from
  /// `__unsafe_unretained` storage, nor one `__bridge` makes of a C pointer;
  /// nor the escape of a block, whose captured C++ pointers ARC does not keep
  /// alive. A rule of the language, not conditional.
  ObjCArc,
  /// A tracing garbage collector that scans the stack (and registers)
  /// conservatively keeps the object alive: it is of a class the extraction
  /// configuration names in `gc_managed_types`, or of a class derived from
  /// one, by the type of the pointer (or the object a reference designates)
  /// used, however the code got it (a cast included, which is charged on
  /// its own). Decides the Lifetime obligations of dereferencing it, of
  /// passing it (CallArgument::Lifetime), and of a use of it the lifetime
  /// safety analysis reports (held by a variable of its own, not loaded from
  /// storage the borrow may be of), so that none is exported. Not the Escape
  /// obligation of storing it: storage the collector does not trace (the
  /// heap of `malloc`) does not keep it alive. Nothing checks the
  /// configuration.
  GcManaged,
  /// The pointer is a pointer field of the object a member function of a
  /// class annotated as owning what its pointer fields point to
  /// (`[[gsl::Owner]]`, Swift's `import_owned`, or a class of owner_types of
  /// the extraction configuration) is called on: the
  /// class is trusted to keep them valid, as an annotation is (the obligation
  /// names it, Obligation::Trusts). Only the Null and Lifetime obligations of
  /// dereferencing `this->p` itself, for a field p the class itself
  /// declares, in its own non-static member functions other than its
  /// constructors and destructor, are so decided, and the Null obligation
  /// of dereferencing a standard smart pointer field (model: Owner invariants);
  /// for a class only owner_types names, which may hold null, only the
  /// Lifetime ones.
  /// The Lifetime obligations of a pointer read out of any object of such a
  /// class that is alive (a field of it, what a `lifetimebound` accessor
  /// returns) are too: of dereferencing it, and those a callee exports for
  /// it as an argument (CallArgument::Owner). So is the Escape obligation of
  /// a store letting no pointer escape but what owner classes own
  /// (PointerHolders::holdsEscaping), naming the outermost owner class
  /// stored, or none for a standard smart pointer, which no summary locates.
  OwnerInvariant,
  /// The pointer only holds addresses of objects of static storage duration
  /// (string literals, variables that are not thread-local, functions), or
  /// is null: what it points to outlives anything it may be stored in, and
  /// is alive whenever it is used. Decides Escape obligations, of the outer
  /// level of a pointer (of every level of a null pointer constant, or of
  /// what a constant initializer stores), and the Lifetime obligation of the
  /// outer level of a pointer passed to a call.
  StaticStorage,
  /// The object a call stores into (the object a member function is called
  /// on, or a constructor constructs) is storage of the caller's own: a
  /// local variable that is not a reference, or a temporary. What the callee
  /// stores in it does not outlive the caller. (So is taken a variable whose
  /// initializer is constant, which only stores what points to static
  /// storage.) Decides Into exports at calls (ExportKind::Into), and Escape
  /// obligations of storing what is only reached through `this` into the
  /// object.
  OwnStorage,
  /// What is stored is a fresh allocation (SmartPointerKnowledge::
  /// isFreshAllocation: `new`, `malloc` and the allocation functions of
  /// system code), or static storage: the function's own storage, which
  /// lets nothing its callers provide escape. Decides Escape obligations.
  /// A store of what an allocator of the extraction configuration returns
  /// is Configured instead, trusting the allocator.
  FreshAllocation,
  /// An annotation of code outside the link unit, which nothing can check,
  /// is trusted (model: Annotations, Outside the link unit):
  /// the Escape obligation of an argument of a parameter declared
  /// `noescape`, at a call of a function the link unit does not define or
  /// through a pointer to a function or a block (CallArgument::NoEscape).
  /// So is WebKit's `NODELETE`, wherever the function is (no checker runs
  /// when compiling), if the translation unit has its body and it frees
  /// no memory: the Lifetime obligation of a use of a borrow that a call of
  /// it invalidates (model: Invalidation).
  /// The charge names the declaration trusted (Obligation::Trusts), which
  /// the summary locates (UnsafetyScoreEntitySummary::TrustedDeclarations),
  /// so that reports list what each is credited.
  UncheckedAnnotation,
  /// The extraction configuration (`--ssaf-unsafety-config`) says the smart
  /// pointer whose `operator->` (or `operator*`, or accessor) gives the
  /// pointer dereferenced is never null: the Null obligation of the
  /// dereference. Nothing checks the configuration, so the charge names the
  /// class trusted (Obligation::Trusts, located as for UncheckedAnnotation)
  /// and reports list what each entry decides. A null check of the pointer
  /// wins (KnownNonNull). Also decides the Escape obligation of storing
  /// what an allocator of the configuration returns (as FreshAllocation),
  /// naming the allocator.
  Configured,
  /// Likewise, but the configuration says the `operator->` of the smart
  /// pointer checks it and stops the program if it is null: trapped.
  ConfiguredTrap,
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
  /// Cast obligation of a cast of a pointer (`static_cast<T *>(p)`), a
  /// Union obligation of reading a member of a union it points to
  /// (`p->m`), or an Escape obligation of storing it (`g = p`), of a
  /// pointer whose every value is that of the parameter
  /// Obligation::Param as the caller passed it (possibly copied, offset or
  /// chosen by a conditional; see ParameterOrigin), or of accessing an
  /// element through a view parameter (passed by value) so passed. A call is
  /// charged it unless what the call knows about the argument decides it
  /// (CallArgument; only Lifetime and Escape obligations can be decided so
  /// far), or it forwards it to a parameter of the caller.
  Argument,
  /// Likewise, but what the call knows about the argument does not decide
  /// it: the operand is computed from the parameter in another way (loaded
  /// through it, converted from an integer, a union passed by value, say),
  /// or from several parameters or the captures of the lambda (exported
  /// for the lowest, see Obligation::Param), or, for a Lifetime obligation, it
  /// is about a
  /// pointer field of a by-value parameter or
  /// of the object a view's accessor is called on; an Escape
  /// obligation of a level below the outer one of what escapes is always
  /// one. A call is charged it unless it forwards that parameter.
  Opaque,
  /// An Escape obligation of storing a value in the object a member function
  /// is called on, or a constructor constructs (in a field of `this`, or in
  /// what such a field holds by value: `this->p = q`, `m_vector.push_back(q)`,
  /// a member initializer), whatever the value is. Its Param is always
  /// ImplicitObjectParam. Whether it escapes depends on where the object is:
  /// a call whose object is storage of the caller's own decides it
  /// (CallArgument::Into, Mechanism::OwnStorage), one that forwards its own
  /// `this` (or a parameter designating the object) exports it in turn, and
  /// any other call is charged it, as `local.p = q` is no escape and
  /// `global.p = q` is one.
  Into,
};

llvm::StringRef toString(ExportKind K);
std::optional<ExportKind> exportKindFromString(llvm::StringRef Name);

/// \returns the verdict that \p M decides.
Verdict getVerdict(Mechanism M);

/// The conditional mechanisms: their checkers run in a separate build.
inline constexpr Mechanism ConditionalMechanisms[] = {
    Mechanism::WebKitRefCounted, Mechanism::WebKitChecked,
    Mechanism::WebKitRetained};

/// \returns whether \p M decides by trusting what an annotation (or the
/// extraction configuration) says, so that the obligations it decides name
/// what they trust (Obligation::Trusts): OwnerInvariant,
/// UncheckedAnnotation, Configured and ConfiguredTrap.
bool trustsAnnotation(Mechanism M);

/// \returns whether \p M trusts a declaration the summary locates
/// (UnsafetyScoreEntitySummary::TrustedDeclarations): those of
/// trustsAnnotation but OwnerInvariant, whose class has a summary.
bool trustsDeclaration(Mechanism M);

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

  Verdict getVerdict() const { return ssaf::getVerdict(By); }

  bool operator==(const ConditionalVerdict &Other) const {
    return By == Other.By;
  }
};

/// Records in \p Conditional, sorted by mechanism, what the conditional
/// mechanism \p M, not yet recorded, decides.
void addConditionalVerdict(std::vector<ConditionalVerdict> &Conditional,
                           Mechanism M);

/// For a Lifetime obligation of a use of a borrow the lifetime safety
/// analysis reports (model: Invalidation), which report it is, for reports
/// to show apart. Ordered so that the larger wins where several borrows are
/// reported used at one location, or copies are merged (mergeReported): a
/// use is invalidated only if no borrow it uses dangles.
enum class ReportedUse : uint8_t {
  /// Not a reported use.
  None,
  /// A use after a call that may reallocate or clear what it borrows, or
  /// after it is reset or destroyed.
  Invalidated,
  /// A use once what it borrows is out of scope or returned, or a borrow
  /// stored into a field or a global that outlives it.
  Dangling,
};

llvm::StringRef toString(ReportedUse R);
std::optional<ReportedUse> reportedUseFromString(llvm::StringRef Name);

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
  /// obligation depends; for an Opaque export that depends on several (or on
  /// the captures of a lambda), the lowest of those that may pass a pointer,
  /// ImplicitObjectParam standing for `this` and the captures (a Lifetime
  /// or Escape one is also counted for each of the others, ExportedFor).
  /// ImplicitObjectParam for the Cast obligation of downcasting `this`, for an
  /// Into export, and for the Lifetime obligation of accessing an element
  /// through `this` in a const member function of a view.
  std::optional<unsigned> Param = std::nullopt;
  /// Identifies the chain of macro expansions the operation comes from (see
  /// getExpansionKey), 0 if it is not in a macro. With the location and the
  /// ordinal, it makes the key of an obligation: the same in every
  /// translation unit that sees the same code, different for each expansion
  /// of a macro (e.g. functions defined by `FOR_EACH(DEFINE)`).
  uint64_t Expansion = 0;
  /// For an obligation decided by trusting what an annotation says (\c By is
  /// one of trustsAnnotation), the entity annotated: the owner class; the
  /// function not defined in the link unit, or the variable, parameter or
  /// field holding the pointer to a function or block called; the
  /// `NODELETE` function; the class (template) of the extraction
  /// configuration. Reports list what each such
  /// entity is credited, for reviewers to audit.
  std::optional<EntityId> Trusts = std::nullopt;
  /// For a Lifetime obligation of a use the lifetime safety analysis
  /// reports, which report it is. Copies keep that of the copy whose verdict
  /// is kept, at equal rank the larger (Dangling; mergeReported).
  ReportedUse Reported = ReportedUse::None;

  /// \returns the verdict when no conditional mechanism is in force.
  Verdict getVerdict() const { return ssaf::getVerdict(By); }

  bool operator==(const Obligation &Other) const {
    return std::tie(Category, File, Line, Column, Ordinal, By, Conditional,
                    Export, Param, Expansion, Trusts, Reported) ==
           std::tie(Other.Category, Other.File, Other.Line, Other.Column,
                    Other.Ordinal, Other.By, Other.Conditional, Other.Export,
                    Other.Param, Other.Expansion, Other.Trusts, Other.Reported);
  }
};

/// How a call reaches its callee, from the best known (merging copies of a
/// call keeps the worse). Unlike the CallGraph summary, which calls
/// every call of a virtual function virtual, a call that names its callee
/// with a qualified name, or that clang devirtualizes (the object's dynamic
/// type is known, or the method or class is final), is Direct.
enum class CallKind : uint8_t {
  /// A call of a function, or of a member function that is not virtual or
  /// that the call names with a qualified name or devirtualizes. For an
  /// overloaded operator written as an operator (`a + b`, `f(x)` for an
  /// object `f`), its location is that of the operator, so that template
  /// code has the same keys whichever operator it calls. The constructor of
  /// a construction is called directly too (an inheriting constructor
  /// stands for the constructor it inherits); the calls an implicit
  /// constructor makes are recorded at the construction instead.
  Direct,
  /// A call of a virtual member function that may reach any of its
  /// overriders, found from the VirtualMethod summaries.
  Virtual,
  /// A call through a pointer to a function or to a member function, a
  /// block, or a type-erased callable (`std::function` and the like): the
  /// callee is not known.
  Indirect,
  /// An Objective-C message: the method is not known (methods are not
  /// scored), but it is not an indirect call.
  Message,
};

llvm::StringRef toString(CallKind K);
std::optional<CallKind> callKindFromString(llvm::StringRef Name);

/// What an argument of a call whose callee may not be known passes (model:
/// Virtual, indirect and unresolved calls), each charged as one argument,
/// whatever it holds.
enum class UnknownArgument : uint8_t {
  /// A pointer to an object (`void *` among them, or an integer a pointer is
  /// converted to), or a value of a class (or a block) holding pointers (a
  /// struct with pointer fields, a view, a closure, a smart pointer to what
  /// holds pointers), charged as one pointer: the callee may dereference it
  /// (Lifetime), index it (Bounds) and store it (Escape).
  Pointer,
  /// An Objective-C object pointer: the callee may dereference it
  /// (Lifetime) and store it (Escape), but not index it, which the language
  /// forbids.
  Object,
  /// The object a reference designates (or the object of a member function,
  /// or the one a constructor constructs): the callee may only store its
  /// address (Escape), as a body is charged neither a dereference nor
  /// indexing of a reference parameter.
  Reference,
};

llvm::StringRef toString(UnknownArgument K);
std::optional<UnknownArgument> unknownArgumentFromString(llvm::StringRef Name);

/// What a call knows about one of its arguments, which decides the
/// obligations the callee exports for the parameter it initializes. An
/// exported obligation of category C for parameter k is, at a call:
///  - for an Argument export, decided by what the argument for k decides
///    about C (Lifetime and Conditional, Escape; nothing decides Bounds,
///    Cast or Union), if anything; for an Into export, by Into;
///  - otherwise, exported by the caller for its own parameter, if the
///    argument forwards it (Forwards), as an Opaque export if it was one;
///  - otherwise, charged at the call.
/// An argument about which nothing is known is not recorded, nor one for a
/// parameter for which a callee the translation unit defines (not virtual)
/// carries nothing (see UnsafetyScoreEntitySummary::Calls). What is known
/// is known where the call is made: once the callee runs, it is the callee's
/// obligations that say what it does with the argument.
///
/// Whether the argument is null decides no exported obligation (the callee
/// checks for null itself), so it is not recorded.
///
/// The arguments of a call whose callee may not be known (an indirect call,
/// or one of a function the translation unit does not define) also record
/// what they pass (IfUnknown), so that the whole-program step can charge
/// what any callee may do with them if no definition is found (model:
/// Virtual, indirect and unresolved calls), decided by the same facts.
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
  /// The index of the parameter of the callee that the argument initializes,
  /// or ImplicitObjectParam for the object a method is called on (or the
  /// object a constructor constructs), which is only recorded when it
  /// forwards the caller's own or is storage of the caller's own.
  unsigned Param;
  /// What decides the Lifetime obligations: LifetimeSafety when the
  /// argument only holds loans of local storage of a caller the analysis
  /// runs on silently (see UnsafetyScoreLifetime.h), which only decides
  /// them for a callee the analysis vouches for too
  /// (FunctionDefinition::LifetimeVouched); StaticStorage when it only
  /// points to objects of static storage duration; WebKitBorrow when it only
  /// holds loans of a live `WTF::Borrow`; OwnerInvariant when it is read out
  /// of an object of an owner class alive during the call (\c Owner). The
  /// last three decide them whatever the callee.
  Mechanism Lifetime = Mechanism::None;
  /// With a Lifetime of OwnerInvariant, the owner class trusted to keep
  /// alive what the argument points to (or designates, or views).
  std::optional<EntityId> Owner = std::nullopt;
  /// What conditional mechanisms would decide about the Lifetime
  /// obligations, as Obligation::Conditional. Only consulted when
  /// \c Lifetime is None, or LifetimeSafety and the callee is not vouched
  /// for. They are in force where they are in force for the
  /// file of the call, not of the obligations.
  std::vector<ConditionalVerdict> Conditional = {};
  /// What decides the Escape obligations: StaticStorage when the argument
  /// is a pointer to (or, for a reference to an object, designates) an
  /// object of static storage duration, or is null. Not what decides the
  /// Lifetime obligations: a local object may be alive during the call, yet
  /// not outlive where the callee stores its address.
  Mechanism Escape = Mechanism::None;
  /// What decides the Lifetime and Escape obligations of the Opaque exports:
  /// StaticStorage when every pointer the argument holds, at every level, is
  /// null or points to static storage that holds no pointers (`nullptr`, a
  /// string literal, what a static storage wrapper of the extraction
  /// configuration makes of one, an immediate invocation whose type points
  /// to no type holding pointers), so that nothing reached through it ends
  /// or is freed.
  Mechanism Opaque = Mechanism::None;
  /// What decides the Into exports (ExportKind::Into): OwnStorage when the
  /// object the argument designates (or, for a pointer, points to) is
  /// storage of the caller's own, so that what the callee stores in it does
  /// not escape the caller.
  Mechanism Into = Mechanism::None;
  /// The index of the caller's own parameter whose value the argument has
  /// exactly (as for ExportKind::Argument): an obligation the call does not
  /// decide is exported by the caller for it. With ForwardsOpaque, the
  /// argument is only computed from it (a field of it, what it points to,
  /// `s.p`, `*pp`): the caller exports what the call does not decide as
  /// Opaque exports. With ForwardsLocal, it may also be a value of the
  /// caller's own (ParameterOrigin::Local: `c ? p : heap()`, `W(p, heap())`):
  /// the call is charged as if it forwarded nothing, once, and the caller
  /// exports for the parameter too. For `this` (ImplicitObjectParam),
  /// ForwardsOpaque
  /// is a part of the object (`&m_x`, the object of `m_x.f()`), or the
  /// object of an accessor of a view a method that is not one calls: it
  /// forwards only the escapes into the object (ExportKind::Into); the call
  /// is charged the rest, its casts among them.
  std::optional<unsigned> Forwards = std::nullopt;
  bool ForwardsOpaque = false;
  bool ForwardsLocal = false;
  /// With ForwardsOpaque, the other parameters of the caller the argument
  /// may be computed from (`c ? p : q`, `W(p, q)`), sorted, after Forwards:
  /// they take its Lifetime and Escape exports too (as Opaque exports), not
  /// its Bounds, Cast and Union exports, which Forwards takes alone.
  std::vector<unsigned> ForwardsAlso = {};
  /// With Forwards, whether the parameter it forwards is a view that knows
  /// its extent (a `std::span`, an `extent_views` class): keeping what the
  /// callee does with it (`b.data()`) in bounds is the caller's own doing, so
  /// the caller does not export the Bounds exports; they are charged once at
  /// its definition.
  bool ForwardsView = false;
  /// For a call whose callee may not be known, what the argument passes, if
  /// a callee may do anything with it that only the caller can make safe.
  std::optional<UnknownArgument> IfUnknown = std::nullopt;
  /// With IfUnknown: the declaration whose `noescape` on the parameter is
  /// trusted unchecked (Mechanism::UncheckedAnnotation, see Annotations
  /// outside the link unit), which decides the Escape obligation of an
  /// unknown callee: the function the call names, or what holds the pointer
  /// to the function or block called.
  std::optional<EntityId> NoEscape = std::nullopt;

  bool operator==(const CallArgument &Other) const {
    return std::tie(Param, Lifetime, Owner, Conditional, Escape, Opaque, Into,
                    Forwards, ForwardsOpaque, ForwardsLocal, ForwardsAlso,
                    ForwardsView, IfUnknown, NoEscape) ==
           std::tie(Other.Param, Other.Lifetime, Other.Owner, Other.Conditional,
                    Other.Escape, Other.Opaque, Other.Into, Other.Forwards,
                    Other.ForwardsOpaque, Other.ForwardsLocal,
                    Other.ForwardsAlso, Other.ForwardsView, Other.IfUnknown,
                    Other.NoEscape);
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
  /// The arguments about which something is known, sorted by parameter.
  std::vector<CallArgument> Arguments = {};
  /// As Obligation::Expansion.
  uint64_t Expansion = 0;

  bool operator==(const CallSite &Other) const {
    return std::tie(Kind, Callee, File, Line, Column, Ordinal, Arguments,
                    Expansion) == std::tie(Other.Kind, Other.Callee, Other.File,
                                           Other.Line, Other.Column,
                                           Other.Ordinal, Other.Arguments,
                                           Other.Expansion);
  }
};

/// How many exported obligations there are, by category and, where a call
/// may decide them (Lifetime and Escape), by how they are exported: those a
/// function exports for a parameter, and those a charge of the whole-program
/// step stands for (UnsafetyScoreAnalysis.h). Only caller-only categories
/// (isCallerOnly) are exported.
struct ExportCounts {
  enum Slot : unsigned {
    LifetimeArgument,
    LifetimeOpaque,
    /// Nothing at a call decides Bounds, Cast and Union exports: one slot
    /// each, however they are exported.
    Bounds,
    Cast,
    Union,
    EscapeArgument,
    EscapeOpaque,
    /// Escapes into the object (ExportKind::Into), only exported for the
    /// implicit object parameter, or for a parameter designating the object
    /// a call forwarding it is made on.
    EscapeInto,
    NumSlots
  };

  std::array<uint64_t, NumSlots> Counts = {};

  static ObligationCategory getCategory(Slot S);
  /// \returns the slot of obligations of category \p C exported as \p K,
  /// none if they cannot be exported (see isCallerOnly).
  static std::optional<Slot> getSlot(ObligationCategory C, ExportKind K);
  static llvm::StringRef getName(Slot S);
  /// \returns whether the exports in slot \p S that a call forwarding its
  /// caller's `this` brings are the caller's (exported for its implicit
  /// object parameter): Cast exports (isExportedForObject), and escapes
  /// into the object. The others are charged at the call.
  static bool isForObject(Slot S);
  /// \returns the slot in which the caller of a call forwarding its
  /// parameter \p From (CallArgument::Forwards) exports for it what the
  /// callee exports in slot \p S for its parameter \p To, unless the call
  /// decides it; none if the call is charged it. For the caller's `this`
  /// (ImplicitObjectParam), only the exports isForObject, and the accesses
  /// through a view if \p To is the callee's `this` too (LifetimeOpaque, as
  /// a view's accessor calling another exports them); of a part of the
  /// object (\p Opaque) only the escapes into it. Otherwise,
  /// for an argument only computed from the parameter (\p Opaque,
  /// CallArgument::ForwardsOpaque), the Argument and Into exports are Opaque
  /// ones; for a parameter it is computed from among others
  /// (\p Also, CallArgument::ForwardsAlso), only the Lifetime and Escape
  /// exports are forwarded.
  static std::optional<Slot>
  getForwardedSlot(Slot S, unsigned From, unsigned To, bool Opaque, bool Also);

  uint64_t &operator[](Slot S) { return Counts[S]; }
  uint64_t operator[](Slot S) const { return Counts[S]; }
  bool empty() const;
  /// Adds \p Other, saturating.
  void add(const ExportCounts &Other);
  /// Keeps the larger count of each slot of this and \p Other.
  void max(const ExportCounts &Other);
  /// Keeps at most one obligation in each slot: what a function exports for
  /// a parameter, its calls' included, so that counts do not multiply along
  /// chains of calls (model: Where obligations are charged). The slots of a
  /// category are kept apart, as a call decides them differently; a call
  /// pays at most one of the Argument and Opaque ones.
  void capPerSlot();

  bool operator==(const ExportCounts &O) const { return Counts == O.Counts; }
  bool operator<(const ExportCounts &O) const { return Counts < O.Counts; }
};

/// Who may call a function, as far as its linkage says.
enum class FunctionVisibility : uint8_t {
  /// Only its translation unit: internal linkage, or no linkage (a lambda).
  Internal,
  /// Code outside the link unit may call it, but has a copy of its own: an
  /// implicit template instantiation, or an inline function of the main file,
  /// hidden or local to a function, which is emitted where it is used
  /// (GVA_DiscardableODR, GVA_AvailableExternally). An inline function of a
  /// header is External: code outside the link unit may include the header.
  Discardable,
  /// Code outside the link unit may call this very definition: it is an API
  /// of the link unit.
  External,
};

llvm::StringRef toString(FunctionVisibility V);
std::optional<FunctionVisibility> visibilityFromString(llvm::StringRef Name);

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

/// An annotation of a definition reports list (model: Annotations).
enum class AnnotationKind : uint8_t {
  /// `noescape` (`[[clang::noescape]]`, `__attribute__((noescape))`) on a
  /// parameter, checked by -Wlifetime-safety-noescape.
  NoEscape,
  /// `lifetimebound` on a parameter, or on the implicit object parameter
  /// (CheckedAnnotation::Param is ImplicitObjectParam then), trusted
  /// unchecked (model: Lifetimebound).
  LifetimeBound,
  /// The function is a boundary function of the extraction configuration
  /// (on the implicit object parameter, ImplicitObjectParam): it exports
  /// nothing, its obligations are charged in its body. Reports list it.
  Boundary,
};

llvm::StringRef toString(AnnotationKind K);
std::optional<AnnotationKind> annotationKindFromString(llvm::StringRef Name);

/// An annotation of a function definition whose credit may depend on a
/// warning checking it. It is located where the function is defined.
struct CheckedAnnotation {
  AnnotationKind Kind = AnnotationKind::NoEscape;
  /// The parameter annotated.
  unsigned Param = 0;
  /// Whether the score trusts it. The copies of a definition merge with OR:
  /// they are the same code.
  bool Trusted = true;
  /// If not trusted, why (a short word, such as "disabled", "fired" or "not
  /// analyzed"), if known; for a boundary function, the pattern of the
  /// extraction configuration that matches it.
  std::string Reason = {};
  /// The name of the parameter, if it has one, for reports.
  std::string ParamName = {};

  /// The copies of a definition have one annotation per key.
  auto key() const { return std::make_tuple(Kind, Param); }
  bool operator==(const CheckedAnnotation &O) const {
    return std::tie(Kind, Param, Trusted, Reason, ParamName) ==
           std::tie(O.Kind, O.Param, O.Trusted, O.Reason, O.ParamName);
  }
};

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
  /// Whether it is a virtual method, so that a whole-program step knows that
  /// the override family has a definition (UnsafetyScoreEntitySummary::empty
  /// says a summary with only such a definition is not empty).
  bool Virtual = false;
  /// Whether the lifetime safety analysis vouches for the function
  /// (LifetimeProofs::Vouches in UnsafetyScoreLifetime.h): it ran, enabled,
  /// reporting nothing, on a body without control flow it does not model.
  /// Only then does what the analysis of a caller proves of an argument
  /// (CallArgument::Lifetime is LifetimeSafety) decide the Lifetime
  /// Argument exports for it. The copies of a definition merge with AND, so
  /// that a function in a header vouches only if every translation unit
  /// analyzes it.
  bool LifetimeVouched = false;
  /// Whether the function is declared, where it is defined, to return a
  /// non-null object pointer (requiresNonNullReturn), so that its returns
  /// are charged for it. The whole-program step drops the Null obligations
  /// trusting its non-null result (Mechanism::UncheckedAnnotation, the
  /// function in Trusts) if it is. The copies merge with
  /// OR: the returns are charged in a copy that declares it.
  bool NonNullReturn = false;
  /// The annotations of the definition whose credit depends on a warning
  /// checking them, sorted by key and unique (model: Annotations). A summary
  /// with any is kept even if it has nothing else, so that how every copy of
  /// the definition fared is merged.
  std::vector<CheckedAnnotation> Annotations = {};
  /// Where copies of the definition in other files are (see
  /// mergeSummaries): at most one per file, sorted by file, none in File.
  /// The whole-program step takes the first by path.
  std::vector<DeclarationLocation> Elsewhere = {};

  DeclarationLocation getLocation() const {
    return {File, Line, Column, Expansion};
  }
  void setLocation(const DeclarationLocation &L) {
    File = L.File;
    Line = L.Line;
    Column = L.Column;
    Expansion = L.Expansion;
  }

  bool operator==(const FunctionDefinition &Other) const {
    return std::tie(File, Line, Column, Expansion, Vis, Virtual,
                    LifetimeVouched, NonNullReturn, Annotations, Elsewhere) ==
           std::tie(Other.File, Other.Line, Other.Column, Other.Expansion,
                    Other.Vis, Other.Virtual, Other.LifetimeVouched,
                    Other.NonNullReturn, Other.Annotations, Other.Elsewhere);
  }
};

/// A declaration outside what the link unit can check, whose annotations
/// obligations of a contributor trust (trustsDeclaration,
/// Obligation::Trusts), as the contributor sees it: for reports to name and
/// locate what they credit it.
struct TrustedDeclaration {
  EntityId Decl;
  /// Its readable name if its entity is no declaration's ("(indirect
  /// callee)", getUnknownCalleeUSR); otherwise empty, and reports name it
  /// from its entity (nameEntitiesFromUSRs in UnsafetyScoreReport.h).
  std::string Name;
  /// As UnsafetyScoreEntitySummary::Internal.
  bool Internal = false;
  /// Where the contributor sees it declared, as for Obligation.
  DeclarationLocation At;
  /// Whether it holds the pointer to a function or block called (a
  /// variable, a parameter or a field), whose callee is not known, rather
  /// than being a function the link unit does not define.
  bool Holder = false;

  auto asTuple() const { return std::tie(Decl, At, Name, Internal, Holder); }
  bool operator==(const TrustedDeclaration &O) const {
    return asTuple() == O.asTuple();
  }
  bool operator<(const TrustedDeclaration &O) const {
    return asTuple() < O.asTuple();
  }
};

/// Where a system root of a translation unit comes from (model: System
/// code).
enum class SystemRootKind : uint8_t {
  /// The sysroot of the compilation (`-isysroot`, `--sysroot`).
  Sysroot,
  /// The builtin headers of the compiler (`<resource dir>/include`).
  Builtin,
  /// The libc++ of the compiler's toolchain.
  ToolchainLibcxx,
  /// A C system include directory of the driver
  /// (`-internal-externc-isystem`), as `/usr/include` on Linux.
  Driver,
  /// A directory given with `--ssaf-unsafety-system-root=`.
  Given,
};

llvm::StringRef toString(SystemRootKind K);
std::optional<SystemRootKind> systemRootKindFromString(llvm::StringRef Name);

/// A directory whose files a translation unit trusted as system code rather
/// than scoring them.
struct SystemRoot {
  /// The directory, resolved (absolute, symbolic links resolved).
  std::string Path;
  SystemRootKind Kind = SystemRootKind::Given;

  auto asTuple() const { return std::tie(Path, Kind); }
  bool operator==(const SystemRoot &O) const {
    return asTuple() == O.asTuple();
  }
  bool operator<(const SystemRoot &O) const { return asTuple() < O.asTuple(); }
};

/// What a translation unit records once rather than for each contributor:
/// the summary of its marker entity (TranslationUnitMarkerUSR).
struct TranslationUnitFacts {
  /// The system roots of the translation unit, sorted by path and unique.
  std::vector<SystemRoot> SystemRoots;
  /// Whether signed overflow is defined to wrap (-fwrapv,
  /// LangOptions::isSignedOverflowDefined), so that the translation unit has
  /// no Overflow obligation but those of `INT_MIN / -1` and `INT_MIN % -1`.
  /// Reports note how many translation units did.
  bool SignedOverflowDefined = false;
  /// Whether the aliasing rules are dropped (-fno-strict-aliasing,
  /// CodeGenOptions::RelaxedAliasing), so that a pointer cast between
  /// integer types of the same representation has no Cast obligation
  /// (UnsafetyScoreModel.md, Casts). Reports note how many translation units
  /// did.
  bool RelaxedAliasing = false;
  /// The fingerprint of the extraction configuration the translation unit
  /// used (`--ssaf-unsafety-config`, UnsafetyScoreExtractionConfig.h), empty
  /// if none, so that results of different configurations are told apart.
  std::string ExtractionConfig;

  bool operator==(const TranslationUnitFacts &O) const {
    return SystemRoots == O.SystemRoots &&
           SignedOverflowDefined == O.SignedOverflowDefined &&
           RelaxedAliasing == O.RelaxedAliasing &&
           ExtractionConfig == O.ExtractionConfig;
  }
};

/// The USR of the entity whose summary every translation unit records its
/// TranslationUnitFacts in. It names no declaration, and has internal
/// linkage, so that linking keeps one for each translation unit.
constexpr llvm::StringLiteral TranslationUnitMarkerUSR =
    "@ssaf@unsafety-score@tu";

/// The prefix of the USRs of the entities that stand for the callee of an
/// indirect call naming no declaration that holds the pointer called
/// (`get_fn()()`), whose non-null result the type of the callee declares:
/// the obligation trusting it names it (Obligation::Trusts), so that reports
/// list the trust as that of an unknown callee, located at the call. One for
/// each call (getUnknownCalleeUSR); it has no summary, and has external
/// linkage, so that linking keeps one for the copies of the call.
constexpr llvm::StringLiteral UnknownCalleeUSRPrefix =
    "@ssaf@unsafety-score@unknown-callee@";

/// \returns the USR of the entity standing for the callee of the indirect
/// call at line \p Line, column \p Column and expansion \p Expansion of the
/// file \p Path: UnknownCalleeUSRPrefix followed by the first 128 bits of
/// the SHA-256 of them, in lowercase hexadecimal.
std::string getUnknownCalleeUSR(llvm::StringRef Path, unsigned Line,
                                unsigned Column, uint64_t Expansion);

/// The prefix of the USRs of file entities: the entity of a file is named by
/// its real path's hash (getFileEntityUSR), and its summary has nothing but
/// the path (UnsafetyScoreEntitySummary::FilePath). It names no declaration,
/// and has external linkage, so that linking keeps one for the link unit.
constexpr llvm::StringLiteral FileEntityUSRPrefix =
    "@ssaf@unsafety-score@file@";

/// \returns the USR of the entity of the file \p Path: FileEntityUSRPrefix
/// followed by the first 128 bits of the SHA-256 of the path, in lowercase
/// hexadecimal.
std::string getFileEntityUSR(llvm::StringRef Path);

struct UnsafetyScoreEntitySummary final : public EntitySummary {
  static constexpr llvm::StringLiteral Name = "UnsafetyScore";

  static SummaryName summaryName() { return SummaryName(Name.str()); }

  SummaryName getSummaryName() const override { return summaryName(); }

  /// The files obligations and calls refer to: their entities, whose
  /// summaries have their paths (FilePath), by real path when it is known.
  /// Unique. A file is one entity in the link unit, so the copies of an
  /// entity merged by linking refer to the same entities for the same files.
  std::vector<EntityId> Files;

  /// The obligations of the contributor, but those it exports
  /// (Mechanism::Exported) as read from a summary file: the whole-program
  /// step only counts those (ExportedFor). The extractor records every exported
  /// obligation here, located; the writer counts them, but the Escape
  /// obligations exported as the very value of a parameter declared `noescape`
  /// (ExportKind::Argument), which the whole-program step charges in the
  /// body where the annotation is trusted, and keeps located.
  std::vector<Obligation> Obligations;

  /// The counts of the obligations exported for each parameter
  /// (Obligation::Param, ImplicitObjectParam for `this`), as summary files
  /// record them. Rows are not empty.
  std::map<unsigned, ExportCounts> ExportedFor;

  /// The calls the contributor makes, in traversal order: only those whose
  /// callee may export obligations, that are virtual or indirect, or that
  /// pass something to a callee that may not be known
  /// (CallArgument::IfUnknown). A
  /// callee may export obligations if it has a parameter that may carry
  /// what a caller-only obligation depends on (a pointer of any kind, a
  /// reference, a class or union, or an integer or enumeration as wide as a
  /// pointer),
  /// is a method or constructor (about the object, ImplicitObjectParam), or
  /// is the call operator of a lambda. Not those of a function the
  /// translation unit defines (not virtual) that carries nothing: that
  /// exports no obligation and forwards no parameter to a call that does,
  /// transitively; nor, for such a function, the arguments for parameters
  /// it carries nothing for, nor what an argument forwarding nothing knows
  /// about exports it does not carry.
  std::vector<CallSite> Calls;

  /// The functions that may export obligations and that may be called where
  /// no call of the contributor shows it, so that their callers cannot all
  /// be known:
  ///  - those it names other than to call them, e.g. to take their address
  ///    (but as a template argument of a template of the scored code, whose
  ///    specializations record what they do with it);
  ///  - the call operators of the lambdas it creates other than to call them
  ///    at once, and those of the objects (of classes outside system headers)
  ///    it passes to code in system headers, as `std::sort` calls a
  ///    comparator. The code of system headers is not looked into: what it
  ///    calls without being given it (a specialization of `std::hash`, a
  ///    function found by argument-dependent lookup) is not seen;
  ///  - the contributor itself if it is `main`, which the startup of the
  ///    program calls, or overrides a method declared in a system header,
  ///    which system code may call.
  /// The rule is conservative: a lambda stored in a variable and only called
  /// through it is taken to escape. Sorted and unique.
  std::vector<EntityId> AddressTaken;

  /// For a contributor that is a class whose member functions trust it to
  /// keep its pointer fields valid (Mechanism::OwnerInvariant): where it is
  /// defined, for reports to locate what they credit it.
  std::optional<DeclarationLocation> OwnerInvariant;
  /// Where copies of the class in other files are defined (see
  /// mergeSummaries): at most one per file, sorted by file, none in the file
  /// of OwnerInvariant. The whole-program step takes the first by path.
  std::vector<DeclarationLocation> OwnerInvariantElsewhere;

  /// The declarations whose annotations its obligations trust unchecked
  /// (trustsDeclaration), each where the contributor sees it.
  /// Unique, sorted when extracted or merged (linking rewrites the entity
  /// ids in place); the copies of a contributor may see one declaration in
  /// several places, of which the whole-program step takes the first by
  /// path, line, column and expansion.
  std::vector<TrustedDeclaration> TrustedDeclarations;

  /// For a contributor that is a function with a body. The extractor keeps a
  /// summary with one even if it has nothing else, so that reports count
  /// every function the link unit scores (ChargedEntity::Defined in
  /// UnsafetyScoreAnalysis.h).
  std::optional<FunctionDefinition> Definition;

  /// The name of the contributor is not recorded: reports decode it from
  /// its USR (getReadableNameFromUSR in UnsafetyScoreReport.h), and its file
  /// is that of its definition.
  ///
  /// Whether the contributor, or a scope enclosing it, has internal linkage
  /// (a static function, an anonymous namespace): other translation units
  /// may have other entities of the same name, which only the file of its
  /// definition tells apart.
  bool Internal = false;

  /// For the marker entity of a translation unit only
  /// (TranslationUnitMarkerUSR), whose summary has nothing else: what the
  /// translation unit records once. It is not a contributor.
  std::optional<TranslationUnitFacts> TranslationUnit;

  /// For the entity of a file only (FileEntityUSRPrefix), whose summary has
  /// nothing else: the path of the file. It is not a contributor.
  std::optional<std::string> FilePath;

  bool empty() const {
    return Obligations.empty() && ExportedFor.empty() && Calls.empty() &&
           AddressTaken.empty() && !OwnerInvariant &&
           TrustedDeclarations.empty() &&
           !(Definition &&
             (Definition->Virtual || !Definition->Annotations.empty())) &&
           !TranslationUnit && !FilePath;
  }

  bool operator==(const UnsafetyScoreEntitySummary &Other) const {
    return std::tie(Files, Obligations, ExportedFor, Calls, AddressTaken,
                    OwnerInvariant, OwnerInvariantElsewhere,
                    TrustedDeclarations, Definition, Internal, TranslationUnit,
                    FilePath) ==
           std::tie(Other.Files, Other.Obligations, Other.ExportedFor,
                    Other.Calls, Other.AddressTaken, Other.OwnerInvariant,
                    Other.OwnerInvariantElsewhere, Other.TrustedDeclarations,
                    Other.Definition, Other.Internal, Other.TranslationUnit,
                    Other.FilePath);
  }
};

/// Merges into the verdict \p By, \p Conditional of a copy of an obligation
/// (the same operation seen in another translation unit or instantiation)
/// that of another copy, keeping the worse. From worst to best: unsafe
/// (nothing decides it; an exported copy counts as unsafe, since its callers
/// decide), conditional (only conditional mechanisms decide it, so a
/// configuration may leave it unsafe), trapped, discharged.
///  - Two conditional copies keep the mechanisms both carry (conservative: a
///    configuration in which each copy is decided by another mechanism counts
///    it unsafe); if none is left, unsafe.
///  - Otherwise, at equal rank, the smaller mechanism (None before Exported),
///    with the conditional mechanisms both carry if it is LifetimeSafety
///    (CallArgument::Conditional), else none.
/// \returns how favorable the verdict \p By, \p Conditional is in the order of
/// mergeVerdict: the worse copy has the lower rank.
unsigned getMergeRank(Mechanism By,
                      const std::vector<ConditionalVerdict> &Conditional);

void mergeVerdict(Mechanism &By, std::vector<ConditionalVerdict> &Conditional,
                  Mechanism OtherBy,
                  const std::vector<ConditionalVerdict> &OtherConditional);

/// \returns what the merged verdict \p By of two copies of an obligation
/// trusts (Obligation::Trusts), given those of the copies, \p Into decided
/// by \p IntoBy and \p From by \p FromBy: nothing unless \p By trusts an
/// annotation (trustsAnnotation), otherwise what a copy so decided trusts,
/// the smaller if both are (the copies of a template's code trust its
/// specializations), by \p Less if given.
std::optional<EntityId>
mergeTrusts(Mechanism By, Mechanism IntoBy, std::optional<EntityId> Into,
            Mechanism FromBy, std::optional<EntityId> From,
            llvm::function_ref<bool(EntityId, EntityId)> Less = nullptr);

/// \returns which report the merge of two copies of an obligation is a use
/// of (Obligation::Reported), given those of the copies before mergeVerdict,
/// \p Into decided by \p IntoBy, \p IntoConditional and \p From by \p FromBy,
/// \p FromConditional: that of the copy whose verdict the merge keeps (the
/// worse, getMergeRank); at equal rank the larger, so a dangling use wins
/// over an invalidated one as it does within a function.
ReportedUse mergeReported(
    Mechanism IntoBy, const std::vector<ConditionalVerdict> &IntoConditional,
    ReportedUse Into, Mechanism FromBy,
    const std::vector<ConditionalVerdict> &FromConditional, ReportedUse From);

/// Merges \p From into \p Into, two summaries of one entity from different
/// translation units: the union of their obligations and calls, keyed as
/// for deduplication (calls also by callee, since the copies of a call of a
/// function with internal linkage call different entities) and merged with
/// mergeVerdict (calls keep what both copies know about their arguments),
/// and of the functions whose address they take, the declarations they
/// trust unchecked (TrustedDeclarations, each where each copy sees it), and
/// the annotations of their definitions, trusted if any copy trusts them.
/// The counts of what they export (ExportedFor), the
/// same for copies of the same code, keep the larger of each slot.
/// The result is sorted, so it does not depend on the
/// order of the merges. Files are ordered by their entities, whose ids depend
/// on the order of linking, so where the copies of an entity are located in
/// different files (its definition, an owner class; only with an ODR
/// violation), the merged summary keeps the first location in each file (by
/// line, column and expansion) as a candidate (FunctionDefinition::Elsewhere,
/// OwnerInvariantElsewhere), and the
/// whole-program step, which knows the paths, takes the first by path, line,
/// column and expansion. Summaries of a file entity must have the same path:
/// different paths are a hash collision, a fatal error.
void mergeSummaries(UnsafetyScoreEntitySummary &Into,
                    const UnsafetyScoreEntitySummary &From);

} // namespace clang::ssaf

#endif // LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORE_H
