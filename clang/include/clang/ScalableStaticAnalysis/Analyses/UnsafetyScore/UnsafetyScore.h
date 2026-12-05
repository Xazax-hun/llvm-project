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
//    UnsafetyScoreNullability.h). The rule is local: a declaration is
//    trusted as this translation unit sees it, whatever others see.
//  - Caller-only obligations (isCallerOnly: Lifetime, Bounds, Cast, Union,
//    Escape) are about what only the caller knows: whether the object a
//    parameter points to is alive, how large its buffer is, what type the
//    object it passes really has, which member of a union it passes is
//    active, whether what it points to outlives where it is stored. One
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
//    `p->f()`. A const member function of a view (a class annotated
//    `[[gsl::Pointer]]`) exports for the object the Lifetime obligations of
//    dereferencing the pointer fields of the view, as Opaque exports: they
//    are about what the view views, which each call pays.
//
// Views: accessing an element through a view of the library (`s[i]` and
// `s.front()` of a `std::span`, the same of a `std::string_view`, `*it` of an
// iterator of a container) has the Lifetime obligation dereferencing the
// pointer the view holds has, about the view: proven by the lifetime safety
// analysis as for a pointer, exported for a view parameter (passed by value),
// and decided at calls by what they know about a view argument, as for a
// pointer argument (UnsafetyScoreLifetime.h). It has no Null obligation (the
// Bounds obligation of accessing an empty view covers it). A range-based for
// over a view is one such access (over an owner, none). A view of the scored
// code is scored in its member functions instead (above).
//
// The summary records what each call knows about its arguments for that
// (CallSite), and the functions that may be called where no call shows it
// (AddressTaken). Whether code outside the link unit may call a function is
// recorded in its FunctionDefinition, and virtual calls are resolved with the
// VirtualMethod summaries.
//
// Calls of unknown callees: the callee of a call through a pointer to a
// function or to a member function, a block or a type-erased callable
// (`std::function`) is not known (an indirect call), nor is that of a call
// of a function the link unit does not define and that is not declared in
// a system header (whose functions are modeled where they are called), nor
// that of a virtual call none of whose overriders the link unit defines. What
// any callee may do with a pointer it is given, and what only the caller can
// make safe, is charged at the call by one generic rule, an estimate: each
// argument that is a pointer, or a value of a class holding pointers (a
// struct with pointer fields, a view, a closure, a block: one argument
// however many it holds), costs one Lifetime obligation (the callee may
// dereference it), one Bounds obligation (it may index it) and one Escape
// obligation (it may store it); one that is a reference (and the object of a
// member function, or the one a constructor constructs, or the object of a
// call through a member pointer) only the Escape obligation, as a body is
// charged neither a dereference nor indexing of a reference parameter (the
// call is charged the dereference, `p->f()`). A null pointer constant passes
// nothing; a conversion to `void *` or to an integer hides no pointer. They
// are decided by what the call knows about its argument (CallArgument) as
// the exports of a known callee are: an argument only pointing to static
// storage is alive and outlives anything (Mechanism::StaticStorage), the
// lifetime analysis or WebKit's rules may decide the Lifetime obligation,
// and `noescape` on the parameter, trusted unchecked (see Annotations
// outside the link unit), the Escape obligation (of the declaration the
// call names; for an indirect call, of the type of the callee where the
// call names what holds the pointer). An argument forwarding a parameter of
// the caller exports what it does not decide, as for a known callee, so
// that such a call in a helper costs as much as written in its callers (one
// computed from a parameter otherwise, `s.p`, exports it as Opaque). The result
// of such a call that its declaration says is non-null (`_Nonnull`,
// `returns_nonnull`) is trusted, as any value declared non-null is, and
// listed (see Annotations outside the link unit; for a function the call
// names, CallSite::NonNullResult, only if no definition is found). A cast
// or a union read is the callee's own: charged in its body, if it is in the
// link unit (once, at its BodyFallback, if its address is taken), and not at
// all otherwise.
//
// Only the whole-program step knows what the link unit defines, so a
// translation unit records with each call whose callee it does not define
// (and each indirect call) what each argument passes (CallArgument::
// IfUnknown: a pointer or a reference) next to what it knows
// about it, and the whole-program step charges the rule above only if no
// function the call may reach has a definition in the link unit; one that
// does is charged what it exports (and, if code outside the link unit may
// call it, its API fallback), never both. A virtual call so charged is also
// an indirect call (charged its base weight); a direct one is not.
//
// Escapes: a pointer (or an object holding pointers: a view, a struct, a
// closure or a block capturing them) escapes the function when it is stored
// where it outlives the call: in a variable of static or thread storage
// duration, through a pointer or a reference (any object the function does
// not own), on the heap (the initializer of a `new`), in an exception, in
// the frame of a coroutine (its parameters), or given to a system function
// that stores it (see below). Whoever uses it later cannot know whether what
// it points to is still alive, so each such store is one Escape obligation,
// however many pointers it stores (a struct of two, a braced list of
// several, a pointer to pointers: the score is an estimate, and one per
// level of indirection counted dozens for one store of an object rich in
// pointers): exported if what is stored depends on a parameter (unless the
// parameter is declared `noescape`, which promises the callers it does not
// escape: if the annotation is checked, the function is charged its escapes,
// see Checked annotations), as an Argument export if it stores exactly one
// pointer that is a parameter, and decided if all it stores only points to
// objects of static storage duration, or is null (Mechanism::StaticStorage),
// at the store or, for an exported one, at the call by what the argument
// is. A null pointer constant, and a value-initialization, store nothing; a
// braced list stores its elements; what a constant initializer stores only
// points to static storage; what a `new` allocates escapes with its pointer
// only (what it holds escapes where it is initialized).
//
// A store in the object a member function is called on (a field of `this`,
// or what it holds by value, as a member initializer or a setter stores) is
// an escape only if that object outlives the caller, which only the caller
// knows: it is exported as an Into export (ExportKind::Into), whatever is
// stored, and decided at each call whose object (or the object a
// constructor constructs) is storage of the caller's own, a local variable
// or a temporary (Mechanism::OwnStorage). So `RefPtr<T> q = p;` into a local
// costs nothing, as `T *raw = p.get();` does, while initializing a variable
// of static storage duration, or what `new` allocates, is charged what the
// constructor stores.
//
// A system function has no summary saying what it stores, so the extractor
// models it where it is called (addSystemStoreEscapes), deliberately
// coarsely:
//  - a parameter declared `lifetime_capture_by` stores its argument in the
//    target (as Sema declares for the standard containers storing views);
//  - a member function that is not `const` and not a lookup (`find`,
//    `count`, `erase`, ...) of a holder of the standard library that may
//    keep pointers (a smart pointer, `std::function`, `std::any`, or a
//    container, `std::optional` and the like one of whose type arguments
//    holds pointers: `std::vector<int *>`, not `std::string`) stores in its
//    object the arguments holding pointers (`push_back(p)`,
//    `push_back(Rec{&x, &y})`, `emplace_back(p, q)`, `reset(p)`), one
//    escape for the call, and an lvalue given to a non-const lvalue
//    reference, which it may keep by reference (`emplace_back(x)` into a
//    container of `std::reference_wrapper`); an argument of class type
//    passed by value (an iterator, an allocator) stores nothing but an
//    initializer list;
//  - an assignment operator of a system header (or a trivial or defaulted
//    one) stores what it assigns, as a built-in assignment does;
//  - `memcpy` and `memmove` (which may be builtins) store what their source
//    points to in their destination, if that holds pointers;
//  - a smart pointer adopts the raw pointer it is constructed from (its type
//    does not show it); an aliasing `std::shared_ptr` (`shared_ptr(owner,
//    p)`) does not keep what it points to alive, wherever it is: an escape;
//  - a block given to a parameter not declared `noescape` may be called once
//    the function returns (`dispatch_async`), and so do the threads that
//    `std::thread` and `std::jthread` start with what they are given, those
//    a few C functions start with it (the argument of `pthread_create`, the
//    context of `dispatch_async_f` and the like), and what `std::async` is
//    given.
// What the free functions of the library store (the algorithms,
// `std::swap`, `std::exchange`) is not looked for, nor what other C
// functions keep (a stream's buffer); a C++ callable given to a system
// function is assumed to be called during the call. Each is an escape where
// its target is not storage of the caller's own (an Into export where it is
// the object a member function is called on). A view (a `gsl::Pointer` type,
// `std::span`, `std::string_view`, `std::reference_wrapper`) has its
// elements elsewhere, and an object holding references
// (`std::tuple<int *&>`) stores through them when assigned: neither is
// storage of the caller's own, though rebinding a local view stores nothing.
// A free function setting what a reference to a local object designates
// (`set(local, p)`) is charged as if the object escaped (only member
// functions have Into exports).
//
// They are recognized syntactically: the escape facts of the lifetime safety
// analysis (OriginEscapesFact) are only computed where Sema runs it (a
// warning flag), are about the loans of local storage an origin holds when
// the function exits rather than about what is stored where, and drop the
// values the analysis does not model, so they cannot be relied on to charge
// every escape. What escapes through a call of a function in the link unit
// is that function's own escape, exported to the call; through a call of a
// function the link unit does not define, an escape of what it is given
// (see Calls of unknown callees). Returning a pointer is not an escape: the
// caller receives it and is charged where it uses (a call result is only proven
// alive through `lifetimebound`, see Lifetimebound) or stores it; but a
// lambda returned (possibly converted, to a `std::function` say) that
// captures a local by reference (or binds an init-capture by reference to
// one) is charged one Escape obligation, as it dangles whoever calls it (the
// use of a capture in its body is no dereference). Only what the return
// statement itself names is looked at, and the initializer of a local
// variable it names, not what is assigned to the variable or what a struct
// returned holds. A store of a
// pointer computed from what is stored already
// (`g += n`, `g = g + n`) is not seen as one either; an integer a pointer is
// converted to (`(uintptr_t)p`) is stored as the pointer (converting it back
// is a Cast obligation).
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
// Metric-only summaries (`--ssaf-unsafety-detail=metric`; the default,
// `full`, is the above): the score without where it comes from, for link
// units too large to keep every location. A contributor's body is a tally
// (Tally): how many obligations of each category it has with each verdict
// (what decides it, what conditional mechanisms would, what it trusts),
// with no location; what it exports is counted as in any summary file
// (ExportedFor). Nothing else is located but by file: its calls (in
// traversal order, each with its position among the calls of its body as
// its Ordinal, kept when calls carrying nothing are dropped; their file is
// that of the definition, and copies merge by position), its definition,
// the owner class and the declarations it trusts keep their file, not their
// lines. Without locations, copies
// of the same code are told apart from code that only looks alike by what
// contributor has them:
//  - the copies of one entity in several translation units are merged when
//    linking, each count of the tally being the larger;
//  - the contributors that have the same code (the instantiations of a
//    template, which have the code of its definition, the lambdas and
//    member functions they define, and the copies of a function with
//    internal linkage defined in a header, which each translation unit
//    including it has) name it (Group: an entity named by a hash of where
//    the code is defined, CodeEntityUSRPrefix), and the whole-program step
//    counts it once: each count of their tallies is the largest of theirs,
//    and their calls at the same position are one call (merged as the
//    copies of a call are). So how many times a template is instantiated
//    does not change the score; an instantiation that has more of some
//    obligations (a branch of `if constexpr`, a call only some
//    instantiations make, which moves the positions of the calls after it)
//    makes the count the larger, not the sum.
// A macro expanded several times in one body counts each time, as it does
// with locations. The whole-program step rejects a link unit mixing
// metric-only and full summaries (TranslationUnitFacts::MetricOnly).
// Reports have the same totals (bar the differences above: an instantiation
// that has an obligation another decides otherwise counts both, where with
// locations the worse is kept) but no heat map.
//
// Objective-C message sends are not recorded as calls; methods are not
// contributors whose obligations are exported.
//
// System code: the standard library, the SDK and the compiler's headers are
// not scored, but trusted as a library and modeled where they are used (the
// "system functions" and "system headers" above). What is system code is
// decided by where the file is, not by what clang calls a system header,
// which the code being scored can claim to be (`#pragma clang
// system_header`, `-isystem` on its own directories, line markers): a file
// is system code if its real path is under one of the system roots of the
// translation unit, derived from the compilation (the sysroot, the
// compiler's builtin headers, its toolchain's libc++, the C system include
// directories of the driver) or given with
// `--ssaf-unsafety-system-root=<dir>`, whether or not clang calls it a
// system header (see UnsafetyScoreSystem.h in the implementation, which
// also lists where clang's own analyses, which keep clang's notion, could
// differ). A function or class is system code if its definition is, when
// the translation unit has it, so that a function a system header declares
// and the project defines is the project's. A function a system header
// declares and the translation unit does not define gets the model of the
// library, even if the link unit defines it. Each translation
// unit records its roots once, in the summary of an entity of its own
// (TranslationUnitMarkerUSR), even if it has nothing else to record.
//
// Casts in the library: a system function whose body converts as an
// unchecked cast does, out of sight of the score, is charged that Cast
// obligation at its call, by the rules of the cast it hides, and exported
// if what it converts depends on a parameter (so `std::bit_cast` costs what
// `__builtin_bit_cast` does, inline or in a helper):
//  - `std::bit_cast<T>(x)` is `__builtin_bit_cast(T, x)`: charged if T may
//    have a trap representation: a pointer (to an object, a function or a
//    member, or a block), a `bool`, in C++ an enumeration without a fixed
//    underlying type, an object of a dynamic class (its virtual table
//    pointer), or an aggregate holding one;
//  - `std::start_lifetime_as<T>(p)` and `std::start_lifetime_as_array<T>(p,
//    n)` are `reinterpret_cast<T *>(p)`, of p before it converts to `void *`;
//  - `std::static_pointer_cast<T>(sp)` is `static_cast<T *>(sp.get())`:
//    charged for a downcast or a conversion from `shared_ptr<void>`;
//    `std::reinterpret_pointer_cast` and `std::const_pointer_cast` are their
//    casts of the pointer; `std::dynamic_pointer_cast` is checked;
//  - byte copies: `memcpy`, `memmove`, `mempcpy`, `memccpy`, `bcopy` (source
//    first), their builtins (`_chk` too) and `__builtin_memcpy_inline`; and
//    the standard algorithms copying into a byte pointer (`std::copy`,
//    `copy_n`, `copy_backward`, `move`, `move_backward`, their `std::ranges`
//    objects, `std::char_traits<C>::copy` and `move`): copying the bytes of
//    an object into one of another type with values its bytes may not be, as
//    `__builtin_bit_cast` would: charged if the type the destination points
//    to (before it converts to `void *`, `char *`, `unsigned char *` or
//    `std::byte *`; of an array, its elements) may have a trap representation
//    and the source points to another type (bytes of no known type, `void *`,
//    `char *` or a range, are another type). A destination of no known type
//    is not charged: what reads it as a typed object is;
//  - byte sets (`memset`, its builtins, `__builtin_memset_inline`): charged
//    as a copy is if the byte is not a constant zero (zero bytes are a null
//    pointer, `false` and a value of every enumeration on the targets the
//    score knows; `bzero` is free).
// The list is deliberately closed: other standard functions convert only
// where the type system checks them (`std::launder`, `std::as_bytes`,
// `std::any_cast`, `std::get`).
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
// Likewise, the Null obligation of dereferencing a standard smart pointer
// field the class itself declares (a `std::unique_ptr` or `std::shared_ptr`
// holding a raw pointer, as the known-non-null analysis tracks them): `*m`,
// `m->f()`, `m.operator*()`, and, for a smart pointer to an array, `m[i]`,
// whose Bounds obligation stays; and the Null and Lifetime obligations of
// dereferencing the pointer it holds (`m.get()->f()`, `*m.get()`). A smart
// pointer's dereference has no Lifetime obligation of its own, and the
// library's hardening, where it checks, is preferred. Not credited: an
// element of an array of smart pointers (`a[0]->f()`), a field of an
// anonymous struct or union member, one of a base class even if named by a
// using-declaration, and one reached through a copy of `this`.
// What a class does with its pointers between calls (a moved-from object
// holding null, a pointer assigned from anything) is part of what it is
// trusted for; what a member function does to them is not: it is not
// trusted, anywhere in it (its lambdas and blocks included, regardless of
// order), for a field it may make null or release: assigning null
// (`p = nullptr`, `m = {}`), `delete p`, `free(p)`, destroying it,
// `m.reset()`, `m.release()`, swapping, moving from (`std::move(m)`, a cast
// to an rvalue reference) or exchanging it (`std::exchange(m, ...)`). What
// other functions it calls do is not seen. What proves an obligation
// otherwise (a null check, the lifetime analysis) is
// preferred.
//
// Checked annotations: `noescape` on a parameter of a function definition
// in the link unit is trusted if and only if the warning validating it,
// -Wlifetime-safety-noescape, is enabled at the declaration
// (DiagnosticsEngine::isIgnored, so `-Wno-...`, `#pragma clang diagnostic
// ignored` and clang's suppression of warnings in what it calls system
// headers all disable it) and silent for it. The warning only sees the
// parameter escape through a return, into a field, a global or the object
// (`this`); the score accepts that, being an estimate that rewards enabling
// the warning. Each translation unit defining the function records whether
// it trusts the annotation (FunctionDefinition::Annotations, with a short
// reason if not), and the copies merge: trusted in any is trusted (the
// definitions are the same code, and a translation unit may not run the
// analysis at all, as an Objective-C++ one does not). Otherwise its credit
// is withdrawn by the whole-program step, and reports list it as untrusted,
// with why. If trusted, the escapes of the parameter itself (Argument
// exports for it: its outer level, exactly) are charged in the body instead
// of being exported to the calls, and so are those a callee exports for an
// argument that forwards the parameter (charged at that call, as in the
// body), so that a callee the link unit defines costs what one it does not
// define does. What the parameter points to, and what is computed from it
// (Opaque exports), is not what the annotation covers: it stays exported.
// The extractor exports the escapes as for any parameter; the whole-program
// step moves them. An annotation is only recorded for a parameter on which
// some Escape obligation depends, or that some call forwards.
// `lifetimebound` is trusted unchecked (see Lifetimebound).
// Annotations outside the link unit: an annotation of code the link unit
// does not have cannot be checked, and is trusted, the score being an
// estimate; what each is credited is listed by reports, for review
// (Mechanism::UncheckedAnnotation, naming the declaration trusted,
// Obligation::Trusts or CallArgument::NoEscape, located by
// UnsafetyScoreEntitySummary::TrustedDeclarations). Code the link unit does
// not have is that of a function it does not define (the declaration a call
// names, recorded with the call, and only charged, so only credited, if
// the whole-program step finds no definition: one it finds is charged what
// it exports, its own `noescape` gated as above), of a virtual call none of
// whose overriders it defines, and of what a pointer to a function, a member
// function or a block may point to. The annotation of the type of such a
// pointer is credited where the call names what holds it (a variable, a
// parameter or a field, through `*` and `.*`), which is the declaration
// trusted; a call through any other expression (a call result, an array
// element) is credited nothing. Reports say "callee unknown" for those, and
// "outside the link unit" for functions. Trusting the type of such a pointer
// still leaves every target charged: a function converts to a pointer whose
// type declares a parameter `noescape` only if its own type does too (the
// types must match; a cast forcing it is a Cast obligation), and a function
// whose address is taken is charged its own escapes (its body fallback, or
// its body if its checked `noescape` keeps them there). Credited:
//  - `noescape` on a parameter: the Escape obligation of the outer level of
//    the argument (the pointer itself, or the object a reference
//    designates, not what it points to), unless what it is decides it
//    (static storage).
//  - `_Nonnull` or `returns_nonnull` on the result: the result is trusted,
//    as any value declared non-null is (see UnsafetyScoreNullability.h);
//    each call relying on it is one Null obligation it discharges, so that
//    reports list it.
// `_Nonnull` parameters of such callees still make the callers charged the
// conversions of their arguments (what the annotation asks of them), and
// `lifetime_capture_by` asks nothing more of the caller than the Escape
// obligations an unresolved call charges anyway; `lifetimebound` of such a
// callee (or of a system function, libc++'s `_LIBCPP_LIFETIMEBOUND`, or
// what clang infers for the standard library) is credited as described in
// Lifetimebound.
// Other annotations need no warning:
//  - `_Nonnull`, `nonnull` and `returns_nonnull` are paid for where values
//    are converted to what they declare (see UnsafetyScoreNullability.h):
//    the conversions are charged whether or not a warning checks them. What
//    no conversion in the link unit pays for (the result of a callee it
//    does not define, a variable it does not define, what code outside it
//    passes) is trusted (the results of callees outside the link unit
//    listed, see above);
//  - `lifetime_capture_by` decides nothing: it is only read on system
//    functions (as their model), where it adds escapes (the WebKit rules the
//    score uses do not follow `lifetimebound` either);
//  - `[[clang::unsafe_buffer_usage]]` is no contract the score credits nor
//    charges: a function of the scored code so annotated is scored as any
//    other, and its calls are charged what it exports, not the Bounds
//    obligation the Safe Buffers model would charge each (annotating it
//    costs nothing more); one of system code, whose body is not scored, is
//    charged that obligation at each call;
//  - owner classes (see Owner invariants) are trusted unchecked, as no
//    warning validates them, and listed by reports for review.
//
// Lifetimebound: the score is an estimate, and `lifetimebound` is credited
// as the lifetime safety analysis uses it. The analysis propagates the
// borrows of the arguments of a call for `lifetimebound` parameters (or of
// its object, for a method so declared) into its result, so what the call
// returns holds their loans, and is credited as they would be (see
// UnsafetyScoreLifetime.h). So:
//  - a dereference of the result (`*pickp(&x)`, `*v.data()`), or of a
//    variable holding it, is plain LifetimeSafety: the callee's annotations
//    are trusted as the analysis trusts them, relying on nothing the score
//    records;
//  - a call returning such an argument that is exactly a parameter of the
//    caller (`as<Foo>(a)->x`, `as` annotated) is that parameter, so its
//    obligations are Argument exports a call decides as it would the
//    parameter itself: a cast helper annotated `lifetimebound` costs what the
//    inline cast does.
// The annotations are trusted wherever the callee is, unchecked: no warning
// checks that a result borrows only from the annotated parameters. Reports
// list the `lifetimebound` annotations of the definitions of the link unit
// (AnnotationKind::LifetimeBound) as unchecked.
//
// Fields of by-value parameters: a pointer field of a parameter passed by
// value (`*b.p` for `Box b`) is what the caller passed, but what a call
// knows about a struct is not looked into: it is an Opaque export.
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
  /// callee that may: what it points to must outlive where it is stored (see
  /// the file comment). One per store.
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
/// object parameter of a method: the object it is called on, `this`. Only
/// Cast and Union obligations about it are exported for it
/// (isExportedForObject), and the stores into it (ExportKind::Into).
constexpr unsigned ImplicitObjectParam = ~0u;

/// \returns whether obligations of category \p C about `this` are exported
/// for the implicit object parameter: what type the object really has and
/// which member of a union in it is active is up to the code naming it. The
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
  /// The pointer is a pointer field of the object a member function of a
  /// class annotated as owning what its pointer fields point to
  /// (`[[gsl::Owner]]`, or Swift's `SWIFT_SELF_CONTAINED`) is called on: the
  /// class is trusted to keep them valid, as an annotation is (the obligation
  /// names it, Obligation::Trusts). Only the Null and Lifetime obligations of
  /// dereferencing `this->p` itself, for a field p the class itself
  /// declares, in its own non-static member functions other than its
  /// constructors and destructor, are so decided, and the Null obligation
  /// of dereferencing a standard smart pointer field (see the file comment).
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
  /// storage.) Only decides Into exports at calls (ExportKind::Into).
  OwnStorage,
  /// An annotation of code outside the link unit, which nothing can check,
  /// is trusted (see Annotations outside the link unit in the file comment):
  /// the Escape obligation of an argument of a parameter declared
  /// `noescape`, at a call of a function the link unit does not define or
  /// through a pointer to a function or a block (CallArgument::NoEscape).
  /// The charge names the declaration trusted (Obligation::Trusts), which
  /// the summary locates (UnsafetyScoreEntitySummary::TrustedDeclarations),
  /// so that reports list what each is credited.
  UncheckedAnnotation,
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
  /// or from several parameters or the captures of the lambda
  /// (Obligation::Params), or, for a Lifetime obligation, the function is a
  /// coroutine, or it is about a pointer field of a by-value parameter or
  /// of the object a view's accessor is called on; an Escape
  /// obligation of a level below the outer one of what escapes is always
  /// one. A call is charged it unless it forwards (one of) what it depends
  /// on.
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
    Mechanism::WebKitRefCounted, Mechanism::WebKitChecked};

/// \returns whether \p M decides by trusting what an annotation says, so that
/// the obligations it decides name what they trust (Obligation::Trusts):
/// OwnerInvariant and UncheckedAnnotation.
bool trustsAnnotation(Mechanism M);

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
  bool operator<(const ConditionalVerdict &Other) const {
    return By < Other.By;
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
  /// obligation depends: always one for Argument, and for Opaque, unless it
  /// depends on several or on lambda captures. ImplicitObjectParam for a Cast
  /// or Union obligation about `this`, and for an Into export.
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
  /// For an obligation decided by trusting what an annotation says (\c By is
  /// OwnerInvariant or UncheckedAnnotation, trustsAnnotation), the entity
  /// annotated: the owner class; the function not defined in the link unit,
  /// or the variable, parameter or field holding the pointer to a function
  /// or block called. Reports list what each such entity is credited,
  /// for reviewers to audit.
  std::optional<EntityId> Trusts = std::nullopt;

  /// \returns the verdict when no conditional mechanism is in force.
  Verdict getVerdict() const { return ssaf::getVerdict(By); }

  /// \returns the verdict when the conditional mechanisms for which
  /// \p InForce returns true are in force: the most favorable of what they
  /// decide, so one mechanism that discharges the obligation is enough.
  Verdict getVerdict(llvm::function_ref<bool(Mechanism)> InForce) const;

  /// Records what the conditional mechanism \p M, not yet recorded,
  /// decides, keeping \c Conditional sorted.
  void addConditional(Mechanism M);

  bool operator==(const Obligation &Other) const {
    return std::tie(Category, File, Line, Column, Ordinal, By, Conditional,
                    Export, Param, Params, Expansion, Trusts) ==
           std::tie(Other.Category, Other.File, Other.Line, Other.Column,
                    Other.Ordinal, Other.By, Other.Conditional, Other.Export,
                    Other.Param, Other.Params, Other.Expansion, Other.Trusts);
  }
};

/// Obligations of a contributor that only differ by where they are, counted,
/// as a metric-only summary records its body (see Metric-only summaries in
/// the file comment).
struct ObligationTally {
  ObligationCategory Category = ObligationCategory::Null;
  /// As Obligation::By, Conditional and Trusts. Exported only for the
  /// Escape obligations exported as the very value of the parameter Param,
  /// declared `noescape` (which the whole-program step charges in the body
  /// if the annotation is trusted); the other exports are counted
  /// (UnsafetyScoreEntitySummary::ExportedFor).
  Mechanism By = Mechanism::None;
  std::vector<ConditionalVerdict> Conditional = {};
  std::optional<EntityId> Trusts = std::nullopt;
  std::optional<unsigned> Param = std::nullopt;
  uint64_t Count = 0;

  auto key() const {
    return std::tie(Category, By, Conditional, Trusts, Param);
  }
  /// What key() refers to, as values.
  using Key =
      std::tuple<ObligationCategory, Mechanism, std::vector<ConditionalVerdict>,
                 std::optional<EntityId>, std::optional<unsigned>>;
  bool operator==(const ObligationTally &O) const {
    return key() == O.key() && Count == O.Count;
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
};

llvm::StringRef toString(CallKind K);
std::optional<CallKind> callKindFromString(llvm::StringRef Name);

/// What an argument of a call whose callee may not be known passes (see
/// Calls of unknown callees in the file comment), each charged as one
/// argument, whatever it holds.
enum class UnknownArgument : uint8_t {
  /// A pointer to an object (`void *` among them, or an integer a pointer is
  /// converted to), or a value of a class (or a block) holding pointers (a
  /// struct with pointer fields, a view, a closure, a smart pointer to what
  /// holds pointers), charged as one pointer: the callee may dereference it
  /// (Lifetime), index it (Bounds) and store it (Escape).
  Pointer,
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
/// An argument about which nothing is known is not recorded. What is known
/// is known where the call is made: once the callee runs, it is the callee's
/// obligations that say what it does with the argument.
///
/// Whether the argument is null decides no exported obligation (the callee
/// checks for null itself), so it is not recorded.
///
/// The arguments of a call whose callee may not be known (an indirect call,
/// or one of a function the translation unit does not define) also record
/// what they pass (IfUnknown), so that the whole-program step can charge
/// what any callee may do with them if no definition is found (see Calls of
/// unknown callees in the file comment), decided by the same facts.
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
  /// runs on silently (see UnsafetyScoreLifetime.h); StaticStorage when it
  /// only points to objects of static storage duration.
  Mechanism Lifetime = Mechanism::None;
  /// What conditional mechanisms would decide about the Lifetime
  /// obligations, as Obligation::Conditional. Only consulted when
  /// \c Lifetime is None. They are in force where they are in force for the
  /// file of the call, not of the obligations.
  std::vector<ConditionalVerdict> Conditional = {};
  /// What decides the Escape obligations: StaticStorage when the argument
  /// is a pointer to (or, for a reference to an object, designates) an
  /// object of static storage duration, or is null. Not what decides the
  /// Lifetime obligations: a local object may be alive during the call, yet
  /// not outlive where the callee stores its address.
  Mechanism Escape = Mechanism::None;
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
  /// Opaque exports.
  std::optional<unsigned> Forwards = std::nullopt;
  bool ForwardsOpaque = false;
  /// For a call whose callee may not be known, what the argument passes, if
  /// a callee may do anything with it that only the caller can make safe.
  std::optional<UnknownArgument> IfUnknown = std::nullopt;
  /// With IfUnknown: the declaration whose `noescape` on the parameter is
  /// trusted unchecked (Mechanism::UncheckedAnnotation, see Annotations
  /// outside the link unit), which decides the Escape obligation of an
  /// unknown callee: the function the call names, or what holds the pointer
  /// to the function or block called.
  std::optional<EntityId> NoEscape = std::nullopt;

  void addConditional(Mechanism M);

  bool operator==(const CallArgument &Other) const {
    return std::tie(Param, Lifetime, Conditional, Escape, Into, Forwards,
                    ForwardsOpaque, IfUnknown, NoEscape) ==
           std::tie(Other.Param, Other.Lifetime, Other.Conditional,
                    Other.Escape, Other.Into, Other.Forwards,
                    Other.ForwardsOpaque, Other.IfUnknown, Other.NoEscape);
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
  /// For a call of a function the translation unit does not define whose
  /// declaration says its result is non-null: that declaration, trusted
  /// unchecked, as the whole-program step lists it (a Null obligation of
  /// the caller at the call, decided by Mechanism::UncheckedAnnotation) only
  /// if it finds no definition, whose returns are otherwise charged for it.
  std::optional<EntityId> NonNullResult = std::nullopt;

  bool operator==(const CallSite &Other) const {
    return std::tie(Kind, Callee, File, Line, Column, Ordinal, Arguments,
                    Expansion, NonNullResult) ==
           std::tie(Other.Kind, Other.Callee, Other.File, Other.Line,
                    Other.Column, Other.Ordinal, Other.Arguments,
                    Other.Expansion, Other.NonNullResult);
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
  /// object parameter): Cast and Union exports (isExportedForObject), and
  /// escapes into the object. The others are charged at the call.
  static bool isForObject(Slot S);

  uint64_t &operator[](Slot S) { return Counts[S]; }
  uint64_t operator[](Slot S) const { return Counts[S]; }
  bool empty() const;
  /// Adds \p Other, saturating.
  void add(const ExportCounts &Other);

  bool operator==(const ExportCounts &O) const { return Counts == O.Counts; }
  bool operator<(const ExportCounts &O) const { return Counts < O.Counts; }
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

/// An annotation of a definition reports list (see Checked annotations in
/// the file comment).
enum class AnnotationKind : uint8_t {
  /// `noescape` (`[[clang::noescape]]`, `__attribute__((noescape))`) on a
  /// parameter, checked by -Wlifetime-safety-noescape.
  NoEscape,
  /// `lifetimebound` on a parameter, or on the implicit object parameter
  /// (CheckedAnnotation::Param is ImplicitObjectParam then), trusted
  /// unchecked (see Lifetimebound in the file comment).
  LifetimeBound,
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
  /// If not trusted, why (a short word, such as "disabled" or "fired"), if
  /// known; if trusted without a check, why ("not analyzed").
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
  /// Whether it is a virtual method. Its summary is kept even if it has no
  /// obligation, so that a whole-program step knows that the override family
  /// has a definition (as is that of a function without internal linkage,
  /// which other translation units may call).
  bool Virtual = false;
  /// The annotations of the definition whose credit depends on a warning
  /// checking them, sorted by key and unique (see Checked annotations in the
  /// file comment). A summary with any is kept even if it has nothing else,
  /// so that how every copy of the definition fared is merged.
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
    return std::tie(File, Line, Column, Expansion, Vis, Virtual, Annotations,
                    Elsewhere) == std::tie(Other.File, Other.Line, Other.Column,
                                           Other.Expansion, Other.Vis,
                                           Other.Virtual, Other.Annotations,
                                           Other.Elsewhere);
  }
};

/// A declaration outside what the link unit can check, whose annotations
/// obligations of a contributor trust (Mechanism::UncheckedAnnotation,
/// Obligation::Trusts), as the contributor sees it: for reports to name and
/// locate what they credit it.
struct TrustedDeclaration {
  EntityId Decl;
  /// Its readable name, as reports name entities (getReadableNameFromUSR in
  /// UnsafetyScoreReport.h; a declaration whose entity is not a USR alone,
  /// such as a parameter, has no USR of its own).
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

/// Where a system root of a translation unit comes from (see System code in
/// the file comment).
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
  /// Whether its summaries are metric-only (`--ssaf-unsafety-detail=metric`,
  /// see Metric-only summaries in the file comment).
  bool MetricOnly = false;

  bool operator==(const TranslationUnitFacts &O) const {
    return SystemRoots == O.SystemRoots && MetricOnly == O.MetricOnly;
  }
};

/// The USR of the entity whose summary every translation unit records its
/// TranslationUnitFacts in. It names no declaration, and has internal
/// linkage, so that linking keeps one for each translation unit.
constexpr llvm::StringLiteral TranslationUnitMarkerUSR =
    "@ssaf@unsafety-score@tu";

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

/// The prefix of the USRs of the entities that stand for code that several
/// contributors have (UnsafetyScoreEntitySummary::Group): the definition of a
/// template, say, which each of its instantiations has. They have no
/// summary, and external linkage, so that linking keeps one for the link
/// unit.
constexpr llvm::StringLiteral CodeEntityUSRPrefix =
    "@ssaf@unsafety-score@code@";

/// \returns the USR of the entity of the code defined at \p Where (a path,
/// line, column and expansion key), hashed as getFileEntityUSR hashes paths.
std::string getCodeEntityUSR(llvm::StringRef Where);

struct UnsafetyScoreEntitySummary final : public EntitySummary {
  static constexpr llvm::StringLiteral Name = "UnsafetyScore";

  static SummaryName summaryName() { return SummaryName(Name.str()); }

  SummaryName getSummaryName() const override { return summaryName(); }

  /// The files obligations and calls refer to: their entities, whose
  /// summaries have their paths (FilePath), by real path when it is known.
  /// Unique. A file is one entity in the link unit, so the copies of an
  /// entity merged by linking refer to the same entities for the same files.
  std::vector<EntityId> Files;

  /// The obligations of the contributor, but those it exports for one
  /// parameter or several (Mechanism::Exported) as read from a summary file:
  /// the whole-program step only counts those (ExportedFor,
  /// ExportedForSeveral). The extractor records every exported obligation
  /// here, located; the writer counts them, but the Escape obligations
  /// exported as the very value of a parameter declared `noescape`
  /// (ExportKind::Argument), which the whole-program step charges in the
  /// body where the annotation is trusted, and keeps located.
  std::vector<Obligation> Obligations;

  /// In a metric-only summary, the obligations of the body instead of
  /// Obligations, counted by what they are but where (see Metric-only
  /// summaries in the file comment), sorted by key and unique.
  std::vector<ObligationTally> Tally;

  /// In a metric-only summary, for a contributor whose code other
  /// contributors have too (an instantiation of a template, a function with
  /// internal linkage defined in a header): the entity of that code
  /// (CodeEntityUSRPrefix). The whole-program step counts the code once,
  /// whichever contributors have it. None for code of its own.
  std::optional<EntityId> Group;

  /// The counts of the obligations exported for each parameter
  /// (Obligation::Param, ImplicitObjectParam for `this`), and for each set
  /// of parameters an Opaque export without one depends on
  /// (Obligation::Params), as summary files record them. Rows are not empty.
  std::map<unsigned, ExportCounts> ExportedFor;
  std::map<std::vector<unsigned>, ExportCounts> ExportedForSeveral;

  /// The calls the contributor makes, in traversal order: only those whose
  /// callee may export obligations, or that are virtual or indirect. A
  /// callee may export obligations if it has a parameter that may carry
  /// what a caller-only obligation depends on (a pointer of any kind, a
  /// reference, a class or union, or an integer or enumeration as wide as a
  /// pointer),
  /// is a method or constructor (about the object, ImplicitObjectParam), or
  /// is the call operator of a lambda. Not those of a function the
  /// translation unit defines (not virtual) that carries nothing: that
  /// exports no obligation and forwards no parameter to a call that does,
  /// transitively.
  std::vector<CallSite> Calls;

  /// The functions that may export obligations and that may be called where
  /// no call of the contributor shows it, so that their callers cannot all
  /// be known:
  ///  - those it names other than to call them, e.g. to take their address;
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
  /// (Mechanism::UncheckedAnnotation), each where the contributor sees it.
  /// Unique, sorted when extracted or merged (linking rewrites the entity
  /// ids in place); the copies of a contributor may see one declaration in
  /// several places, of which the whole-program step takes the first by
  /// path, line, column and expansion.
  std::vector<TrustedDeclaration> TrustedDeclarations;

  /// For a contributor that is a function with a body.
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
    return Obligations.empty() && Tally.empty() && ExportedFor.empty() &&
           ExportedForSeveral.empty() && Calls.empty() &&
           AddressTaken.empty() && !OwnerInvariant &&
           TrustedDeclarations.empty() &&
           !(Definition &&
             (Definition->Virtual || !Definition->Annotations.empty())) &&
           !TranslationUnit && !FilePath;
  }

  bool operator==(const UnsafetyScoreEntitySummary &Other) const {
    return std::tie(Files, Obligations, Tally, Group, ExportedFor,
                    ExportedForSeveral, Calls, AddressTaken, OwnerInvariant,
                    OwnerInvariantElsewhere, TrustedDeclarations, Definition,
                    Internal, TranslationUnit, FilePath) ==
           std::tie(Other.Files, Other.Obligations, Other.Tally, Other.Group,
                    Other.ExportedFor, Other.ExportedForSeveral, Other.Calls,
                    Other.AddressTaken, Other.OwnerInvariant,
                    Other.OwnerInvariantElsewhere, Other.TrustedDeclarations,
                    Other.Definition, Other.Internal, Other.TranslationUnit,
                    Other.FilePath);
  }
};

/// \returns the slot of ExportCounts that counts the obligation \p O
/// exported by the function \p D, unless it is not exported or stays
/// located: an Escape obligation exported as the very value of a parameter
/// declared `noescape`, which the whole-program step charges in the body if
/// the annotation is trusted.
std::optional<ExportCounts::Slot>
getCountedSlot(const Obligation &O, const std::optional<FunctionDefinition> &D);

/// Makes \p S, as extracted, a metric-only summary (see Metric-only
/// summaries in the file comment): its exported obligations counted, the
/// others tallied, and nothing located but by file. The calls keep their
/// ordinals, which the extractor sets to their positions. Only the files the
/// summary still refers to are kept, that of the definition (or of the owner
/// class, or else that of the first obligation or call) first.
/// \returns the indices the files kept had, in their new order; Files, if
/// set, is rewritten.
std::vector<unsigned> makeMetricOnly(UnsafetyScoreEntitySummary &S);

/// Merges into the verdict \p By, \p Conditional of a copy of an obligation
/// (the same operation seen in another translation unit or instantiation)
/// that of another copy, keeping the worse. From worst to best: unsafe
/// (nothing decides it; an exported copy counts as unsafe, since its callers
/// decide), conditional (only conditional mechanisms decide it, so a
/// configuration may leave it unsafe), trapped, discharged.
///  - Two conditional copies keep the mechanisms both carry (conservative: a
///    configuration in which each copy is decided by another mechanism counts
///    it unsafe); if none is left, unsafe.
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
/// by \p IntoBy and \p From by \p FromBy: nothing unless \p By trusts an
/// annotation (trustsAnnotation), otherwise what a copy so decided trusts,
/// the smaller if both are (the copies of a template's code trust its
/// specializations).
std::optional<EntityId> mergeTrusts(Mechanism By, Mechanism IntoBy,
                                    std::optional<EntityId> Into,
                                    Mechanism FromBy,
                                    std::optional<EntityId> From);

/// Merges \p From into \p Into, two summaries of one entity from different
/// translation units: the union of their obligations and calls, keyed as
/// for deduplication (calls also by callee, since the copies of a call of a
/// function with internal linkage call different entities) and merged with
/// mergeVerdict (calls keep what both copies know about their arguments),
/// and of the functions whose address they take, the declarations they
/// trust unchecked (TrustedDeclarations, each where each copy sees it), and
/// the annotations of their definitions, trusted if any copy trusts them.
/// The counts of what they export (ExportedFor, ExportedForSeveral), the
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
