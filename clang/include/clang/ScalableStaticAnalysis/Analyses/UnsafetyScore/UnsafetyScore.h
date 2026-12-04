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
//    each translation unit records how it sees the declarations with
//    external linkage its contributors use (TranslationUnitFacts::Views, and
//    UnsafetyScoreEntitySummary::Views for where each is charged), what
//    relies on one says so (Obligation::Assumes), and the whole-program step
//    charges what relies on a declaration that translation units see
//    differently (see NullabilityView).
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
//    dereferencing the pointer fields of the view: they are about what the
//    view views, which the call decides as it would for a pointer.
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
// Indirect calls: the callee of a call through a pointer to a function or
// to a member function, a block or a type-erased callable (`std::function`)
// is not known, so what it exports is not either. What any callee may do
// with a pointer it is given, and what only the caller can make safe, is
// charged at the call as obligations of the caller, one per level of
// indirection of each argument (and of the object of a call through a
// member pointer): its pointers, references and views, those of the fields
// of what it holds or points to (IndirectionCounter in the extractor: only
// pointers and references nest, a cycle counts as one more), and what a
// conversion to `void *` hides. For each, a Lifetime obligation (the callee
// may dereference it), a Bounds obligation (it may index it) and an Escape
// obligation (it may store it), but for the outer level of a parameter the
// type of the callee declares `noescape`, whose annotation is trusted
// unchecked when the call names what holds the pointer (see Annotations
// outside the link unit), and only the Escape obligation for
// the object a reference designates (a body is charged neither a
// dereference nor indexing of a reference parameter). A null pointer
// constant passes nothing; a `void *`, or an owner that is not a template
// (`std::any`), counts one level. They are obligations as any other: what
// the call knows about its argument (CallArgument) decides those of the outer
// level as it decides the exports of a known callee (an argument only pointing
// to static storage is alive and outlives anything, Mechanism::StaticStorage),
// and they are exported if the argument depends on a parameter, so that an
// indirect call in a helper costs as much as written in its callers. A cast
// or a union read is the callee's own: charged in its body, if it is in the
// link unit (once, at its BodyFallback, since its address is taken), and not
// at all otherwise. (Each pointer a field of what an argument holds or points
// to holds is a level of its own, so an object of a class rich in pointers
// counts many: 63 for the object of a method of LLVM's `Function`. Whether
// those should rather count as one level is an open question; summaries write
// the obligations of consecutive levels with the same verdict as one record, so
// the count costs little space.)
//
// Unresolved calls: a call of a function that the link unit does not define
// and that is not declared in a system header (whose functions are modeled
// where they are called), and a virtual call none of whose overriders the
// link unit defines, are charged the same obligations about their arguments
// (and about the object of a member function, or the object a constructor
// constructs, of which only the escape: the call is charged the
// dereference, `p->f()`), decided the same way
// (static storage, null, what the lifetime analysis or WebKit's rules prove
// about the outer level; `noescape` on the parameter of the declaration the
// call names, trusted unchecked, see Annotations outside the link unit) and
// exported the same way
// (a helper calling such a function costs as much as the call inline). The
// result of such a call that its declaration says is non-null (`_Nonnull`,
// `returns_nonnull`) is one Null obligation of the call, which no return of
// the callee converting to it pays for: trusted unchecked likewise. Only
// the whole-program step knows what the link unit defines, so a translation
// unit records them with each call of a function it does not define itself
// (CallSite::IfUnresolved), and the whole-program step charges them only if
// no function the call may reach has a definition in the link unit; one
// that does is charged what it exports (and, if code outside the link unit
// may call it, its API fallback), never both. A virtual call so charged is
// also an indirect call; a direct one is not. A cast or a union read is the
// callee's own, as for an indirect call: not charged.
//
// Escapes: a pointer (or an object holding pointers: a view, a struct, a
// closure or a block capturing them) escapes the function when it is stored
// where it outlives the call: in a variable of static or thread storage
// duration, through a pointer or a reference (any object the function does
// not own), on the heap (the initializer of a `new`), in an exception, in
// the frame of a coroutine (its parameters), or given to a system function
// that stores it (see below). Whoever uses it later cannot know whether what
// it points to is still alive, so each level of indirection of what is
// stored (as for indirect calls) is an Escape obligation where it is stored:
// exported if what is stored depends on a parameter (unless the parameter is
// declared `noescape`, which promises the callers it does not escape: if the
// annotation is checked, the function is charged its escapes, see Checked
// annotations), decided for the outer level of a pointer
// if it only points to objects of static storage duration, or is null
// (Mechanism::StaticStorage), at the store or, for an exported one, at the
// call by what the argument is. A null pointer constant, and a
// value-initialization, store nothing; a braced list stores its elements;
// what a constant initializer stores only points to static storage; what a
// `new` allocates escapes with its pointer only (what it holds escapes
// where it is initialized).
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
// models it where it is called (addSystemStoreEscapes):
//  - a parameter declared `lifetime_capture_by` stores its argument in the
//    target (as Sema declares for the standard containers storing views);
//  - a member function that is not `const` and not a lookup (`find`,
//    `count`, `erase`, ...) stores in its object, and a function stores in
//    the arguments of its non-const lvalue reference parameters (`swap`,
//    `exchange`), what the other arguments pass by value or by reference
//    (`push_back(p)`, `store(p)`, `insert(it, p)`, `reset(p)`), if the
//    object may hold it (the same type, a pointer to a base of it, one of the
//    type arguments of the class template, a `T *` for a smart pointer to
//    T, or any class that is not a template holding pointers): a stream
//    printing a view holds none of it. What a parameter whose type is
//    deduced from its argument forwards (`emplace_back(Args &&...)`) is
//    stored if the object holds pointers at all (an lvalue holding none
//    is kept by reference, as by `std::reference_wrapper`). An argument of
//    class type passed by value (an iterator, an allocator) stores nothing
//    but an initializer list, and the elements of a pair of iterators
//    (`insert(pos, b, e)`, `assign(b, e)`);
//  - a free function that is not a lookup (the non-modifying algorithms:
//    `find`, `count`, `accumulate`, `for_each`, ...), and the call operator
//    of a function object (`std::ranges::copy`), store in the elements of
//    the non-const pointers, iterators and ranges they are given (not those
//    their template names input iterators) the elements of the others (the
//    first of each pair, not those it names output iterators), the values
//    they are given, and what a callable they are given returns, its
//    captures (`std::generate`); a range is not its own destination
//    (`std::sort(a, a + n)`), and an element type must be able to hold
//    what is stored (writing a buffer to a `FILE *` stores none of it);
//    `memcpy` and `memmove` (which may be builtins) store the elements of
//    their source in their destination;
//  - a smart pointer adopts the raw pointer it is constructed from (its type
//    does not show it); an aliasing `std::shared_ptr` (`shared_ptr(owner,
//    p)`) does not keep what it points to alive, wherever it is: an escape;
//  - a block given to a parameter not declared `noescape` may be called once
//    the function returns (`dispatch_async`), and so do the threads that
//    `std::thread` and `std::jthread` start with what they are given; a C++
//    callable given to a system function is otherwise assumed to be called
//    during the call, as the standard algorithms do;
//  - a small table (getKeptArguments; the C headers have no attribute for
//    it) names the arguments some C functions keep past the call or give
//    another thread: the argument of `pthread_create`, the context of
//    `dispatch_async_f` and the like, the buffer of `setvbuf`, the value of
//    `pthread_setspecific`, and everything `std::async` is given.
// Each is an escape where its target is not storage of the caller's own (an
// Into export where it is the object a member function is called on). A
// view (a `gsl::Pointer` type, `std::span`, `std::string_view`,
// `std::reference_wrapper`) has its elements elsewhere, and an object
// holding references (`std::tuple<int *&>`) stores through them when
// assigned: neither is storage of the caller's own, though rebinding a local
// view stores nothing. A free function setting what a reference to a local
// object designates (`set(local, p)`) is charged as if the object escaped
// (only member functions have Into exports).
//
// They are recognized syntactically: the escape facts of the lifetime safety
// analysis (OriginEscapesFact) are only computed where Sema runs it (a
// warning flag), are about the loans of local storage an origin holds when
// the function exits rather than about what is stored where, and drop the
// values the analysis does not model, so they cannot be relied on to charge
// every escape. What escapes through a call of a function in the link unit
// is that function's own escape, exported to the call; through a call of a
// function the link unit does not define, an escape of what it is given
// (see Unresolved calls). Returning a pointer is not an escape: the caller
// receives it and is charged where it uses (a call result is only proven
// alive through `lifetimebound`, see Lifetimebound) or stores it; but a closure
// that captures a local by reference (or binds an init-capture by reference to
// one) is charged one Escape obligation per such capture if the function may
// return it, as it dangles whoever calls it (the use of a capture in its body
// is no dereference): the lambdas in a returned value, through what may hold
// one (`std::function`, a struct, a smart pointer; not what a call computes
// from a lambda, as an algorithm's result), and those of the local variables it
// names, through their initializers and what is assigned to them. A store of a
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
// declares and the translation unit does not define may still be defined by
// the link unit: its calls are recorded as those of any function, and what
// the model of the library charges at them is charged only if the link unit
// has no definition (CallSite::IfUnresolved), never both. Each translation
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
// preferred. A Null obligation decided by what declarations say
// (DeclaredNonNull, relying on Obligation::Assumes) keeps no owner invariant
// to fall back on: if translation units see those declarations differently,
// it is unsafe rather than trusting the class.
//
// Checked annotations: an annotation of code in the link unit that changes
// what is charged is only trusted where the warning that validates it
// checked it: the warning is
// enabled at the annotated declaration (DiagnosticsEngine::isIgnored, so
// `-Wno-...`, `#pragma clang diagnostic ignored` and clang's suppression of
// warnings in what it calls system headers all disable it), the analysis
// emitting it ran on the definition, and it reported nothing about the
// declaration; nor may the score itself see the annotation violated. Each
// translation unit defining the function records how the annotation fared
// there (FunctionDefinition::Annotations), and the copies merge
// (mergeAnnotationCheck): violated in any is untrusted, otherwise checked in
// any is trusted (the definitions are the same code, and a translation unit
// may not run the analysis at all, as an Objective-C++ one does not).
// Otherwise its credit is withdrawn by the whole-program step, and reports
// list it as untrusted, with why. These annotations are:
//  - `noescape` on a parameter of a function definition, validated by
//    -Wlifetime-safety-noescape (the lifetime safety analysis), which only
//    sees the parameter escape through a return, into a field, a global or
//    the object (`this`). An escape the score itself sees (a store where it
//    outlives the function, `*out = p`, `new S{p}`, a store into a system
//    container or into what `new` allocates, a constructor initializer, a
//    coroutine frame; any Escape obligation depending on the parameter, at
//    any level, but those charged for what a callee that is not known may
//    do with its arguments) makes it violated: only escapes the score cannot
//    be sure of are left to the promise. If trusted, the escapes of the
//    parameter itself (Argument exports for it: its outer level, exactly)
//    are charged in the body instead of being exported to the calls, and so
//    are those a callee exports for an argument that forwards the parameter
//    (charged at that call, as in the body), so that a callee the link unit
//    defines costs what one it does not define does. What the parameter
//    points to, and what is computed from it (Opaque exports), is not what
//    the annotation covers: it stays exported. The extractor exports the
//    escapes as for any parameter; the whole-program step moves them. An
//    annotation is only recorded for a parameter on which some Escape
//    obligation depends, or that some call forwards.
//  - `lifetimebound` on a parameter (or on the implicit object parameter) of
//    a function definition, see Lifetimebound.
// Annotations outside the link unit: an annotation of code the link unit
// does not have cannot be checked, and is trusted, the score being an
// estimate; what each is credited is listed by reports, for review
// (Mechanism::UncheckedAnnotation, naming the declaration trusted,
// Obligation::Trusts, located by UnsafetyScoreEntitySummary::
// TrustedDeclarations). Code the link unit does not have is that of a
// function it does not define (the declaration a call names, recorded with
// the call, CallSite::IfUnresolved, and only charged, so only credited, if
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
// its body if its checked `noescape` keeps them there); a function converts
// to a pointer whose result is `_Nonnull` only if it declares it too (and
// then its returns are converted) or the conversion, once, is a Null
// obligation. A declaration of a callee that names another symbol
// (`__asm__("name")`, `alias`, `weakref`, `ifunc`) gets no credit: the code
// it reaches may be a definition of the link unit under another name, which
// the whole-program step does not match with it. Credited:
//  - `noescape` on a parameter: the Escape obligation of the outer level of
//    the argument (the pointer itself, or the object a reference
//    designates, not what it points to), unless what it is decides it
//    (static storage);
//  - `_Nonnull` or `returns_nonnull` on the result: the Null obligation of
//    the call (dereferences of the result trust the declaration, as for any
//    call).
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
//    the conversions are charged whether or not a warning checks them. The
//    result a callee declares non-null that no return converting it pays
//    for (an indirect call whose function type declares it, or the call of
//    a function the link unit does not define, see Unresolved calls) is
//    trusted as an annotation outside the link unit (see above), and charged
//    if an indirect call names nothing holding the pointer. Not paid: a
//    variable declared `_Nonnull` (`extern int *_Nonnull g;`) that no
//    translation unit of the link unit defines, whose initialization is not
//    seen; the summaries do not record which translation unit defines a
//    variable;
//  - `lifetime_capture_by` decides nothing: it is only read on system
//    functions (as their model), where it adds escapes (the WebKit rules the
//    score uses do not follow `lifetimebound` either);
//  - `[[clang::unsafe_buffer_usage]]` moves Bounds obligations to the calls
//    (ExportKind::Contract), which are charged;
//  - owner classes (see Owner invariants) are trusted unchecked, as no
//    warning validates them, and listed by reports for review.
//
// Lifetimebound: the score is an estimate, and `lifetimebound` is credited
// as the lifetime safety analysis uses it. The analysis propagates the
// borrows of the arguments of a call for `lifetimebound` parameters (or of
// its object, for a method so declared) into its result; taking the result
// to borrow only from them (what it may borrow from the other arguments is
// ignored), a value a call returns is as exact as those arguments, and the
// call is trusted not to end the object it is given for such a parameter
// (its result would dangle at once), though it may invalidate what the
// object owns: every other borrow of the object made before the call (what
// an earlier call returned, `int *a = grow(v); grow(v); *a`) stops being
// proven there. So:
//  - a dereference of the result (`*pickp(&x)`, `*v.data()`), or of a local
//    copy of it, is proven when the arguments are borrows of local storage
//    the analysis proves alive there (it warns otherwise), relying on the
//    callee's annotations (Mechanism::LifetimeBound, naming the callee in
//    Obligation::Trusts, located by TrustedDeclarations); one relying on
//    several callees is not, nor is an argument of a call relying on any
//    (nothing records the trust there);
//  - a call returning such an argument that is exactly a parameter of the
//    caller (`as<Foo>(a)->x`, `as` annotated) is an Argument export of that
//    parameter relying on them (an exported obligation with Trusts), so that
//    a call decides it as it would the parameter itself: a cast helper
//    annotated `lifetimebound` costs what the inline cast does. An argument
//    so computed does not forward the parameter.
// The whole-program step decides whether the annotations are trusted: those
// of a callee the link unit defines only if checked there
// (FunctionDefinition::Annotations, AnnotationKind::LifetimeBound, every one
// of the definition), by -Wlifetime-safety-lifetimebound-violation (the
// annotated parameter, or the object, is returned) and
// -Wlifetime-safety-suggestions (no parameter, nor the object, is returned
// unannotated), both enabled and silent, together with
// -Wlifetime-safety-return-stack-addr (no local storage is returned): no
// warning checks that the result borrows only from the annotated
// parameters, but those check what the analysis can see (not what it does
// not model: a global, what a parameter points to, the result of an
// unannotated call; nor a function returning the annotated parameter on
// some paths and a global, a `new` allocation or an unannotated field on
// others, which no warning reports). A proof whose call is given an
// argument whose use the analysis reports is not credited. Those of a callee
// the link unit does not define, or of system code, are trusted unchecked, as
// annotations outside the link unit. An untrusted proof is unsafe; an untrusted
// Argument export is Opaque. Reports list every annotated declaration with what
// it discharges.
//
// Fields of by-value aggregates: a pointer field of a parameter of
// aggregate class type passed by value that the function never changes
// (`*b.p` for `Box b`) is the parameter's (ParameterOrigin::Exact): an
// Argument export, which a call decides for its argument when every pointer
// the argument's fields are initialized with (a braced list, `Box{&x}`, or a
// local variable initialized by one and only copied, `Box b{&x}; f(b);`) is
// proven alive, null or static storage (CallArgument::Lifetime), as the
// pointer passed itself would be (`f(&x)`).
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
  /// Reading a member of a union that may not be its active member (in C,
  /// where reading another member reinterprets its bytes, only a member
  /// that may have a trap representation, e.g. a pointer).
  Union,
  /// Storing a pointer where it outlives the function, or passing it to a
  /// callee that may: what it points to must outlive where it is stored (see
  /// the file comment). One per level of indirection of what escapes.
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
  /// the Escape obligation of the outer level of an argument of a parameter
  /// declared `noescape`, and the Null obligation of a result declared
  /// non-null, at a call of a function the link unit does not define (in
  /// CallSite::IfUnresolved) or through a pointer to a function or a block.
  /// The obligation names the declaration trusted (Obligation::Trusts), which
  /// the summary locates (UnsafetyScoreEntitySummary::TrustedDeclarations),
  /// so that reports list what each is credited.
  UncheckedAnnotation,
  /// As LifetimeSafety, the analysis relying on the `lifetimebound`
  /// annotations of one callee (Obligation::Trusts): the pointer holds what
  /// a call of it returns, which only borrows from its arguments for
  /// `lifetimebound` parameters (or its object, for a method declared
  /// `lifetimebound`), so it is alive while they are; or what the analysis
  /// proved alive was given to such a parameter, which the call is then
  /// trusted not to end. Only decides Lifetime obligations of dereferences.
  /// The whole-program step decides whether the annotations are trusted: if
  /// the link unit defines the callee, only if a warning checks them there
  /// (FunctionDefinition::Annotations, AnnotationKind::LifetimeBound);
  /// otherwise (a function the link unit does not define, or system code),
  /// unchecked, as an annotation outside the link unit (located by
  /// UnsafetyScoreEntitySummary::TrustedDeclarations). An untrusted one
  /// decides nothing. See Lifetimebound in the file comment.
  LifetimeBound,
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
  /// coroutine or may end the object before the dereference (other than
  /// by the call of an unknown callee the obligation is about, whose own
  /// business that is); an Escape
  /// obligation of a level below the outer one of what escapes is always
  /// one. A call is charged it unless it forwards (one of) what it depends
  /// on.
  Opaque,
  /// A Bounds obligation, without a parameter, of a function annotated
  /// `[[clang::unsafe_buffer_usage]]`. The attribute is the contract that
  /// callers check the bounds: each call is charged one Bounds obligation
  /// by the Safe Buffers model already, which stands for all of them
  /// (CallSite::ContractOrdinal), so they are not charged again at calls.
  Contract,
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
  /// ImplicitObjectParam for a Cast or Union obligation about `this`, and for
  /// an Into export.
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
  /// OwnerInvariant, UncheckedAnnotation or LifetimeBound, trustsAnnotation),
  /// the entity annotated: the owner class; the function not defined in the
  /// link unit, or the variable, parameter or field holding the pointer to a
  /// function or block called; the callee whose `lifetimebound` annotations
  /// a proof relies on. For an Argument export, the callee whose
  /// `lifetimebound` annotations make it one (see Lifetimebound): Opaque if
  /// they are not trusted. Reports list what each such entity is credited,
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
/// The arguments of an indirect call are not recorded: its callee exports
/// nothing known, and what any callee may do with them is charged at the
/// call as obligations of the caller, which what the call knows about them
/// decides likewise (see the file comment).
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
  /// What decides the Lifetime obligations: LifetimeSafety when every value
  /// the argument may have is the address of an object of the caller's own
  /// automatic storage that has not ended; StaticStorage when it only points
  /// to objects of static storage duration.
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
  /// decide is exported by the caller for it.
  std::optional<unsigned> Forwards = std::nullopt;

  void addConditional(Mechanism M, bool Suppressed);

  bool operator==(const CallArgument &Other) const {
    return std::tie(Param, Lifetime, Conditional, Escape, Into, Forwards) ==
           std::tie(Other.Param, Other.Lifetime, Other.Conditional,
                    Other.Escape, Other.Into, Other.Forwards);
  }
};

/// The first ordinal of the obligations of a call whose callee may have no
/// definition in the link unit (CallSite::IfUnresolved). Summaries write
/// them relative to it.
constexpr unsigned UnresolvedOrdinalBase = 1u << 30;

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
  /// The arguments about which something is known, sorted by parameter;
  /// none for an indirect call.
  std::vector<CallArgument> Arguments = {};
  /// As Obligation::Expansion.
  uint64_t Expansion = 0;
  /// For a call whose callee may have no definition in the link unit (see
  /// the file comment): the obligations of the caller about what the callee
  /// may do with its arguments (and with the object of a member function),
  /// as an indirect call is charged them, decided and exported as any
  /// obligation of the caller. The whole-program step charges them only if
  /// no function the call may reach is defined in the link unit (the
  /// callee's own exports apply otherwise). Their ordinals start at
  /// UnresolvedOrdinalBase, so that they are never merged with obligations
  /// of the body at the same place. Sorted by key; none for an indirect
  /// call, whose obligations are the body's. For a call of a function a
  /// system header declares and the translation unit does not define (see
  /// System code in the file comment), they are instead what the model of
  /// the library charges at the call, which only applies if the link unit
  /// does not define it either.
  std::vector<Obligation> IfUnresolved = {};

  bool operator==(const CallSite &Other) const {
    return std::tie(Kind, Callee, File, Line, Column, Ordinal, ContractOrdinal,
                    Arguments, Expansion, IfUnresolved) ==
           std::tie(Other.Kind, Other.Callee, Other.File, Other.Line,
                    Other.Column, Other.Ordinal, Other.ContractOrdinal,
                    Other.Arguments, Other.Expansion, Other.IfUnresolved);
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

/// An annotation whose credit depends on a warning checking it (see Checked
/// annotations in the file comment).
enum class AnnotationKind : uint8_t {
  /// `noescape` (`[[clang::noescape]]`, `__attribute__((noescape))`) on a
  /// parameter, checked by -Wlifetime-safety-noescape.
  NoEscape,
  /// `lifetimebound` on a parameter, or on the implicit object parameter
  /// (CheckedAnnotation::Param is ImplicitObjectParam then), checked by
  /// -Wlifetime-safety-lifetimebound-violation and
  /// -Wlifetime-safety-suggestions (see Lifetimebound in the file comment).
  LifetimeBound,
};

llvm::StringRef toString(AnnotationKind K);
std::optional<AnnotationKind> annotationKindFromString(llvm::StringRef Name);

/// How the warning validating an annotation fared. The copies of a
/// definition merge with mergeAnnotationCheck.
enum class AnnotationCheck : uint8_t {
  /// The warning was enabled at the declaration, its analysis ran on the
  /// definition, and it reported nothing: the annotation is trusted.
  Checked,
  /// The warning was enabled, but its analysis did not run on the
  /// definition (its CFG could not be built, or is larger than the
  /// analysis's budget).
  NotAnalyzed,
  /// The warning was disabled at the declaration or the definition (or
  /// clang does not run the analysis on it at all).
  Disabled,
  /// The warning reported a violation of the annotation.
  Fired,
  /// The score itself sees the annotation violated (for `noescape`, an
  /// escape of the parameter it charges), whatever the warning says.
  Violated,
};

llvm::StringRef toString(AnnotationCheck C);
std::optional<AnnotationCheck> annotationCheckFromString(llvm::StringRef Name);

/// \returns how an annotation that the copies of a definition checked as
/// \p A and \p B fared: violated (Fired, then Violated, the worse) if
/// either is; otherwise Checked if either is, since the copies are the same
/// code; otherwise the worse of the two (Disabled after NotAnalyzed).
AnnotationCheck mergeAnnotationCheck(AnnotationCheck A, AnnotationCheck B);

/// An annotation of a function definition whose credit depends on a warning
/// checking it.
struct CheckedAnnotation {
  AnnotationKind Kind = AnnotationKind::NoEscape;
  /// The parameter annotated.
  unsigned Param = 0;
  /// Where the parameter is declared in the definition, as for Obligation.
  DeclarationLocation At;
  AnnotationCheck Check = AnnotationCheck::Checked;
  /// Where copies of the definition in other files declare the parameter
  /// (see mergeSummaries): at most one per file, sorted by file, none in the
  /// file of At. The whole-program step takes the first by path.
  std::vector<DeclarationLocation> AtElsewhere = {};

  /// The copies of a definition have one annotation per key.
  auto key() const { return std::make_tuple(Kind, Param); }
  bool operator==(const CheckedAnnotation &O) const {
    return std::tie(Kind, Param, At, Check, AtElsewhere) ==
           std::tie(O.Kind, O.Param, O.At, O.Check, O.AtElsewhere);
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
  /// has a definition.
  bool Virtual = false;
  /// The parameters declared non-null that the body relies on where code
  /// outside the link unit may call it, sorted: no conversion of what such a
  /// call passes is charged, so a report that treats the exported API as
  /// open charges a Null obligation for each of them at the definition.
  std::vector<unsigned> TrustedParams = {};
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
    return std::tie(File, Line, Column, Expansion, Vis, Virtual, TrustedParams,
                    Annotations, Elsewhere) ==
           std::tie(Other.File, Other.Line, Other.Column, Other.Expansion,
                    Other.Vis, Other.Virtual, Other.TrustedParams,
                    Other.Annotations, Other.Elsewhere);
  }
};

/// A declaration outside what the link unit can check, whose annotations
/// obligations of a contributor trust (Mechanism::UncheckedAnnotation,
/// Obligation::Trusts), as the contributor sees it: for reports to name and
/// locate what they credit it.
struct TrustedDeclaration {
  EntityId Decl;
  /// Its readable name, as UnsafetyScoreEntitySummary::ReadableName.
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
  /// What the root is, wherever it is, for comparing with reports made
  /// elsewhere: for a sysroot with an SDKSettings.json, the canonical name
  /// and version of the SDK; for the compiler's own directories, its
  /// version. Empty otherwise: the path says (relative to the root of the
  /// configuration of a report, for a given root).
  std::string Identity = {};
  /// Whether the root does not look like what its kind says: a sysroot with
  /// neither an SDKSettings.json nor a usr/include, builtin headers without
  /// stddef.h. Reports warn: such a root may trust the code being scored.
  bool Unexpected = false;

  auto asTuple() const { return std::tie(Path, Kind, Identity, Unexpected); }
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
  /// How the translation unit sees the declarations its contributors use, as
  /// UnsafetyScoreEntitySummary::Views says, without where they are
  /// declared: one view per declaration and shape, recorded once for the
  /// translation unit (a view depends on the declaration, not on the
  /// contributor seeing it). The whole-program step compares them across
  /// translation units. A contributor itself only keeps its views that
  /// declare something non-null, located where it is charged for them if
  /// the declaration is inconsistent. Unique; sorted when extracted, in any
  /// order once linked (linking rewrites the entity ids in place).
  std::vector<NullabilityView> Views = {};

  bool operator==(const TranslationUnitFacts &O) const {
    return SystemRoots == O.SystemRoots && Views == O.Views;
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

struct UnsafetyScoreEntitySummary final : public EntitySummary {
  static constexpr llvm::StringLiteral Name = "UnsafetyScore";

  static SummaryName summaryName() { return SummaryName(Name.str()); }

  SummaryName getSummaryName() const override { return summaryName(); }

  /// The files obligations and calls refer to: their entities, whose
  /// summaries have their paths (FilePath), by real path when it is known.
  /// Unique. A file is one entity in the link unit, so the copies of an
  /// entity merged by linking refer to the same entities for the same files.
  std::vector<EntityId> Files;

  std::vector<Obligation> Obligations;

  /// The calls the contributor makes, in traversal order: only those whose
  /// callee may export obligations, or that are virtual or indirect. A
  /// callee may export obligations if it has a parameter that may carry
  /// what a caller-only obligation depends on (a pointer of any kind, a
  /// reference, a class or union, or an integer or enumeration as wide as a
  /// pointer),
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
  /// recorded, and that declare something non-null (\c At): the place it is
  /// charged when the declaration is inconsistent. The others are only
  /// recorded with the views of its translation unit
  /// (TranslationUnitFacts::Views), as those are too. Unique, sorted when
  /// extracted or merged (linking rewrites the entity ids in place); the
  /// copies of a contributor in several translation units may have several
  /// views of one declaration.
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
  /// The files copies of the contributor are declared in besides NameFile
  /// (see mergeSummaries), sorted. The whole-program step takes the first
  /// by path.
  std::vector<unsigned> NameFilesElsewhere;
  /// Whether the contributor, or a scope enclosing it, has internal linkage
  /// (a static function, an anonymous namespace): other translation units
  /// may have other entities of the same name, which only NameFile tells
  /// apart.
  bool Internal = false;

  /// For the marker entity of a translation unit only
  /// (TranslationUnitMarkerUSR), whose summary has nothing else: what the
  /// translation unit records once. It is not a contributor.
  std::optional<TranslationUnitFacts> TranslationUnit;

  /// For the entity of a file only (FileEntityUSRPrefix), whose summary has
  /// nothing else: the path of the file. It is not a contributor.
  std::optional<std::string> FilePath;

  bool empty() const {
    return Obligations.empty() && Calls.empty() && AddressTaken.empty() &&
           Views.empty() && OpenNonNull.empty() && !OwnerInvariant &&
           TrustedDeclarations.empty() &&
           !(Definition &&
             (Definition->Virtual || !Definition->Annotations.empty())) &&
           !TranslationUnit && !FilePath;
  }

  bool operator==(const UnsafetyScoreEntitySummary &Other) const {
    return std::tie(Files, Obligations, Calls, AddressTaken, Views, OpenNonNull,
                    OwnerInvariant, OwnerInvariantElsewhere,
                    TrustedDeclarations, Definition, ReadableName, NameFile,
                    NameFilesElsewhere, Internal, TranslationUnit, FilePath) ==
           std::tie(Other.Files, Other.Obligations, Other.Calls,
                    Other.AddressTaken, Other.Views, Other.OpenNonNull,
                    Other.OwnerInvariant, Other.OwnerInvariantElsewhere,
                    Other.TrustedDeclarations, Other.Definition,
                    Other.ReadableName, Other.NameFile,
                    Other.NameFilesElsewhere, Other.Internal,
                    Other.TranslationUnit, Other.FilePath);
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
/// by \p IntoBy and \p From by \p FromBy: nothing unless \p By trusts an
/// annotation (trustsAnnotation), otherwise what a copy so decided trusts,
/// the smaller if both are (the copies of a template's code trust its
/// specializations). Copies decided by LifetimeBound trusting different
/// callees are proven by neither: the callers of mergeTrusts (mergeSummaries,
/// the whole-program step) make them unsafe, and Argument exports relying on
/// different callees Opaque.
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
/// declarations open to code outside the link unit, the declarations they
/// trust unchecked (TrustedDeclarations, each where each copy sees it) and
/// the parameters their definitions rely on, and the annotations of their
/// definitions, each with the checks of the copies merged
/// (mergeAnnotationCheck). The result is sorted, so it does not depend on the
/// order of the merges. Files are ordered by their entities, whose ids depend
/// on the order of linking, so where the copies of an entity are located in
/// different files (the file it is named in, its definition, an annotated
/// parameter, an owner class; only for the file it is named in or with an ODR
/// violation), the merged summary keeps the first location in each file (by
/// line, column and expansion) as a candidate (NameFilesElsewhere,
/// FunctionDefinition:: Elsewhere, CheckedAnnotation::AtElsewhere,
/// OwnerInvariantElsewhere), and the whole-program step, which knows the paths,
/// takes the first by path, line, column and expansion. Summaries of a file
/// entity must have the same path: different paths are a hash collision, a
/// fatal error.
void mergeSummaries(UnsafetyScoreEntitySummary &Into,
                    const UnsafetyScoreEntitySummary &From);

} // namespace clang::ssaf

#endif // LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORE_H
