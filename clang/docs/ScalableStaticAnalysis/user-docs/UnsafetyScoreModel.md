# Unsafety Score Model

:::{WARNING}
The analysis is experimental and changes often. This page describes analysis
version 17 (`UnsafetyScoreAnalysisVersion`). The header comments of
`clang/include/clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/` are the
reference; if this page and the code disagree, the code is right.
:::

This page describes what the UnsafetyScore analysis counts, where it charges
each count, and how far the result can be trusted. For how to run the tools,
write a configuration and read a report, see
[Unsafety Score](UnsafetyScore.md).

## What the score counts

### Obligations

An operation creates one *obligation* for each way it can go wrong. For
example, `*p` creates a Null obligation and a Lifetime obligation. Each
obligation has one of the categories below. The score counts obligations, not
expressions or lines.

| Category | Created by | Charged |
|---|---|---|
| `null` | Dereferencing a raw pointer (`*p`, `p->m`, `p[i]`, `p->*m`). Dereferencing a `std::unique_ptr` or `std::shared_ptr`. A conversion to a pointer declared non-null (see [Nullability](#nullability)). | callee-checkable |
| `lifetime` | Dereferencing a raw pointer. Accessing an element through a view (`s[i]`, `s.front()`, `*it`; see [Views](#views)). One per level of indirection of each argument of an indirect or unresolved call. | caller-only |
| `bounds` | Raw pointer arithmetic or indexing, unless the index is a constant inside the array. Element access of standard containers (`operator[]`, `front`, `back`, `pop_back`, `subspan`, ...). Arithmetic and dereference of standard library iterators. Operations that `-Wunsafe-buffer-usage` reports (`memcpy`, ...). Calls of `[[clang::unsafe_buffer_usage]]` functions. One per level of each argument of an indirect or unresolved call. | caller-only |
| `cast` | A cast that the type system does not check (see [Casts](#casts)). | caller-only |
| `union` | Reading or taking a reference or address of a union member that may not be active. In C, only members of a type that [may hold invalid values](#types-that-may-hold-invalid-values) count. | caller-only |
| `escape` | Storing a pointer, or an object that holds pointers, where it outlives the function. One per level of indirection (see [Escapes](#escapes)). | caller-only |
| `overflow` | Signed integer arithmetic that may overflow, after promotion. | callee-checkable |
| `div-by-zero` | Integer division or remainder by a value that is not a nonzero constant. | callee-checkable |
| `shift` | A shift whose amount may be negative or too large. | callee-checkable |
| `conversion` | A floating-point to integer conversion. | callee-checkable |
| `precondition` | Another library precondition, for example dereferencing an empty `std::optional`. | callee-checkable |

### Types that may hold invalid values

Some types have values that their bytes alone do not make valid. Reading bytes
of another type as one of these types is undefined behavior or produces a
value that is unsafe to use. The score treats these types as types that *may
hold invalid values*:

- pointers: object pointers, function pointers, member pointers and block
  pointers;
- `bool`;
- in C++, enumerations without a fixed underlying type. Their values are
  limited to the bits that their enumerators need. A scoped enumeration, an
  enumeration with a fixed underlying type (`enum E : int`), and every C
  enumeration have all the values of their underlying type;
- classes with a virtual table pointer (dynamic classes: virtual functions or
  virtual bases);
- arrays, structs and classes that hold any of the above, in a field or a
  base.

### Casts

A Cast obligation is created by a conversion that the type system does not
check:

- a pointer conversion between types that may not alias, including `void *`
  to `T *`, explicit or (in C) implicit;
- an integer to pointer conversion;
- a base to derived conversion (`static_cast` downcast);
- reinterpreting a member pointer;
- `reinterpret_cast<T &>`;
- casting away a qualifier, at any level;
- `__builtin_bit_cast` to a type that
  [may hold invalid values](#types-that-may-hold-invalid-values);
- the library functions that hide one of these conversions (see
  [Casts in the library](#casts-in-the-library)).

These conversions do not create Cast obligations: `T *` to `void *`, conversion
to `char *`, `unsigned char *` or `std::byte *`, a signed or unsigned variant
of the same type, `dynamic_cast`, and Objective-C object or block pointer
conversions.

### Casts in the library

System code is not scored, so a cast inside a system function would be
invisible. The functions below are charged, at each call, the Cast obligation
of the conversion they perform, by the rules of that conversion. Like any cast,
it is exported when what it converts depends on a parameter. `std::bit_cast` in
a helper therefore costs the same as `__builtin_bit_cast` written inline.

| Call | Charged as | Charged when |
|---|---|---|
| `std::bit_cast<T>(x)` | `__builtin_bit_cast(T, x)` | `T` [may hold invalid values](#types-that-may-hold-invalid-values) |
| `std::start_lifetime_as<T>(p)`, `std::start_lifetime_as_array<T>(p, n)` | `reinterpret_cast<T *>(p)` | `T` may not alias what `p` points to |
| `std::static_pointer_cast<T>(sp)` | `static_cast<T *>(sp.get())` | a downcast, or a conversion from `shared_ptr<void>` |
| `std::reinterpret_pointer_cast<T>(sp)` | `reinterpret_cast<T *>(sp.get())` | the types may not alias |
| `std::const_pointer_cast<T>(sp)` | `const_cast<T *>(sp.get())` | a qualifier is removed |
| [byte copies](#byte-copies) | `__builtin_bit_cast` of the copied bytes | the destination may hold invalid values, and the source has another type |
| [byte sets](#byte-copies) | `__builtin_bit_cast` of the byte | the destination may hold invalid values, and the byte is not a constant zero |

For `std::start_lifetime_as`, the type that `p` points to is taken before `p`
is converted to `void *`. `std::dynamic_pointer_cast` is checked and is not
charged.

The list is closed. Other standard functions convert only where the type
system checks the conversion (`std::launder`, `std::as_bytes`,
`std::any_cast`, `std::get`).

#### Byte copies

These functions copy bytes, and are charged as described above:

- `memcpy`, `memmove`, `mempcpy`, `memccpy`, `bcopy` (which takes the source
  first), their `std::` forms, their `__builtin_` forms, the fortified
  `__builtin___memcpy_chk`, `__builtin___memmove_chk`,
  `__builtin___mempcpy_chk` and `__builtin___memccpy_chk`, and
  `__builtin_memcpy_inline`;
- the standard algorithms `std::copy`, `std::copy_n`, `std::copy_backward`,
  `std::move` (the three-argument algorithm), `std::move_backward`, their
  `std::ranges` forms, and `std::char_traits<C>::copy` and `move`, but only
  when the destination is a byte pointer (`char *`, `unsigned char *`,
  `std::byte *`). Copying into elements of another type assigns them, and the
  type system checks the assignment.

These functions set bytes:

- `memset`, `__builtin_memset`, `__builtin___memset_chk` and
  `__builtin_memset_inline`.

The types are those of the pointers as written at the call, before any
conversion to `void *`, `char *`, `unsigned char *` or `std::byte *`. For an
array, the element type is used.

- A copy is charged when the destination
  [may hold invalid values](#types-that-may-hold-invalid-values) and the source
  points to a different type. A source of no known type (`void *`, `char *`,
  or a range) counts as a different type.
- A set is charged when the destination may hold invalid values and the byte
  is not a constant whose low eight bits are zero. Zero bytes make a null
  pointer, `false`, and the zero value of an enumeration on every supported
  target (zero is in the range of every enumeration), so
  `memset(&s, 0, sizeof s)` and `bzero` cost no Cast.
- A copy or set whose destination has no known type (`void *`, `char *`) is
  not charged. The cast that later reads the destination as a typed object is.
- A copy between objects of the same type is not charged, so ordinary copies
  of structs that contain pointers cost nothing extra.

What these rules miss is listed once, under
[Byte copies that are not charged](#byte-copies-that-are-not-charged).

### Verdicts and mechanisms

Each obligation gets a verdict:

| Verdict | Meaning | Cost |
|---|---|---|
| unsafe | Nothing shows that the obligation holds. | the category's weight |
| discharged | An analysis or a rule proves that the obligation holds. | 0 (reported as credit) |
| trapped | A violation stops the program instead of causing undefined behavior. | 0 (credit) |
| exported | The function's callers must decide it, so the obligation is charged to them (see [Where obligations are charged](#where-obligations-are-charged)). | charged at the calls |
| allowlisted | The project configuration trusts the code (report-level outcome). | 0 (credit) |
| not-counted | An API fallback charge, and the configuration treats the API as closed (report-level outcome). | 0 (credit) |

A *mechanism* decides the verdict. The table below lists each mechanism, the
verdict it gives, and the categories it can decide; the notes after the table
give the conditions.

| Mechanism | Verdict | Decides |
|---|---|---|
| `known-non-null` | discharged | null |
| `flow-nullability` | discharged | null (conversions only) |
| `declared-non-null` | discharged | null |
| `constant-index` | discharged | bounds |
| `lifetime-safety` | discharged | lifetime |
| `lifetimebound` | discharged | lifetime (dereferences) |
| `static-storage` | discharged | lifetime and escape (outer level) |
| `own-storage` | discharged | `into` exports |
| `owner-invariant` | discharged | null and lifetime |
| `unchecked-annotation` | discharged | escape (outer level of an argument) and null (a call's result) |
| `webkit-ref-counted` | discharged, conditional | lifetime |
| `webkit-checked` | trapped, conditional | lifetime |
| `sanitizer` | trapped | null, bounds, overflow, div-by-zero, shift, conversion, nullability conversions |
| `trapv` | trapped | overflow |
| `hardening` | trapped | bounds, precondition, null of smart pointers |

- `known-non-null`: the pointer is non-null on every path to the use, for
  example after a check, after an earlier dereference, or after assigning a
  non-null value (`p = new T` without `std::nothrow`,
  `p = std::make_unique<T>()`, `p.reset(new T)`), and nothing between
  may have changed it. A check is `if (p)`, `if (!p) return;`,
  `p != nullptr`, or, for a `std::unique_ptr` or `std::shared_ptr`, `if (p)`
  or `if (p.get())`. These pointers are followed:
  - Local variables and parameters (raw or standard smart pointers) whose
    address is never taken and that are only assigned by whole statements.
    Only those assignments change them; a call does not. A smart pointer
    must also only be observed (`*`, `->`, `[]`, `get`, `bool`, comparisons).
    Calling `reset`, moving it, or passing it by reference makes it follow
    the next rule instead.
  - Values in memory: fields (`m` and `this->m` in a member function,
    `p->a`, `r.a` through a reference, `s.a` of a parameter passed by value,
    `p->a->b`), global and static variables, and other local variables. The
    check is forgotten at any call (except to functions declared `const` or
    `pure`, target-independent builtins that write no memory and return a
    value, and the observers of standard smart pointers listed above),
    destructor, `new` or `delete`, inline assembly, atomic operation or
    access to an `_Atomic` object, or volatile access. A store to a field of
    the same type in any class forgets it. So does a store to the variable
    it is rooted at, or any other store that may write a pointer, such as
    `*pp = q` or a store through a reference field. Under the strict aliasing
    rules a store of an `int`, say, cannot write a pointer; with
    `-fno-strict-aliasing` any store except to a followed local variable
    forgets every value in memory. Stores to union members, and to objects of
    class or array type, forget every value in memory. Volatile and atomic
    pointers, union members, and a `std::unique_ptr` whose deleter names
    another `pointer` type are not followed. Neither are values in memory in
    coroutines, or in Objective-C functions where automatic reference
    counting releases objects.

  The analysis is sound for programs without data races: there, another
  thread changes a value the function reads only across a synchronization
  (an atomic access or a call), which forgets it. Code in lambdas, blocks, and default
  arguments is analyzed separately or not at all. Exceptions reset what is
  known. A check discharges the Null obligation of a smart pointer's
  dereference even where `hardening` would also trap it, and that of an
  owner's field, which `owner-invariant` would otherwise discharge.
- `flow-nullability`: the dataflow pointer nullability model proves it. The
  model runs only on functions without loops, and within a budget.
- `declared-non-null`: the pointer is declared `_Nonnull`, every conversion to
  it is charged, and every translation unit sees the declaration the same way.
- `constant-index`: a constant index inside a known array bound.
- `lifetime-safety`: `-Wlifetime-safety` is enabled where the operation is,
  and the analysis proves that the pointer (or the view) holds only live
  local storage. If the warning is disabled, this mechanism gives no credit.
- `lifetimebound`: as `lifetime-safety`, where the pointer is (or was copied
  from) the result of a call whose `lifetimebound` parameters, or object, the
  analysis takes it to borrow from, or where a call was given the storage for
  such a parameter (see [Lifetimebound](#lifetimebound)). The callee's
  annotations must be trusted, and the report lists the callee with its
  credit.
- `static-storage`: the pointer only points to static storage, or is null;
  or the view, passed to a call, views only static storage (a string literal,
  a global array).
- `own-storage`: the object of a call is a local variable or a temporary of
  the caller.
- `owner-invariant`: the pointer (or standard smart pointer) is a field of
  `this` in an owner class (see
  [Owner invariants](#owner-invariants)). The class is trusted, and the report
  lists it.
- `unchecked-annotation`: an annotation of code outside the link unit, which
  nothing can check, is trusted (see [Annotations](#annotations)). The report
  lists each declaration trusted with its credit.
- `webkit-ref-counted` and `webkit-checked`: the WebKit SaferCpp rules for
  ref-counted objects and for `CheckedPtr`-capable objects. They count only
  where the configuration puts the family in force. A dereference is decided
  where the checkers would report it (the object of a call they check) or
  where every origin of its pointer is one their rules accept; an argument of
  a call they check is decided for the Lifetime obligations its callee
  exports. What the checkers accept is trusted to keep the object alive, and
  `[[clang::suppress]]` changes nothing.
- `sanitizer`: a UBSan check that cannot recover (trapping, or not in
  `-fsanitize-recover`), enabled in the function (not disabled by
  `no_sanitize`, nor by the ignorelist for the main file, the function's
  location or the operation's). Every operation of the function the check
  covers is taken to be trapped, whatever details of code generation may
  drop some checks. AddressSanitizer does not count.
- `trapv`: `-ftrapv` (not for division).
- `hardening`: the system library's implementation of the operation contains a
  check that stops the program. This includes libc++ hardening and bounded
  iterators.

Suppressing a warning (`#pragma clang unsafe_buffer_usage begin/end`,
`[[clang::suppress]]`) changes nothing: the obligation stays unsafe.

A *conditional* mechanism depends on a checker that runs in a separate build.
The summary records what the mechanism would decide, and the report applies it
only where the configuration says the checker is in force.

Analyses that depend on a warning (lifetime safety, for example) give credit
only where that warning is enabled at the operation. `-Wno-...`,
`#pragma clang diagnostic ignored`, and clang's suppression of warnings in
system headers therefore never earn credit.

### Weights and penalty

The penalty is the sum, over the parts that cost, of the weight of their
category. The default weight is 1000 millipoints (1 point) per obligation. An
indirect call costs an additional `indirect_call.base` (default 100). All sums
saturate at 64 bits, and the JSON report writes amounts as strings.

## Where obligations are charged

The guiding rule: charge each obligation where it can be fixed, so that
moving code into a helper does not hide it.

### Callee-checkable and caller-only obligations

- **Callee-checkable** categories (`null`, `overflow`, `div-by-zero`, `shift`,
  `conversion`, `precondition`) are about values the function can check
  itself. They are charged once in the body and never exported. One null check
  in `deref` fixes every call, so `deref(p) + deref(q)` costs **one** Null
  obligation.
- **Caller-only** categories (`lifetime`, `bounds`, `cast`, `union`, `escape`)
  depend on what only the caller knows: whether the object is alive, how big
  the buffer is, what type the object really has, which union member is
  active, and whether the pointee outlives where it is stored. If such an
  obligation depends on a parameter (or a lambda capture) and nothing in the
  function decides it, it is *exported*. It is not charged in the body; each
  call of the function is charged instead, unless the call decides it for its
  argument. When the analysis is unsure, it exports rather than charging once.

A function exports an obligation only for a parameter that can carry it: a
pointer of any kind (to an object, a function or a member, or a block), a
reference, a class or union, or an integer or enumeration at least as wide as
a pointer. Obligations that depend only on other parameters (`bool`, `int`,
`double`, `float`) stay in the body.

### Export kinds

| Kind | What it is |
|---|---|
| `argument` | The operand is exactly the parameter's value: possibly copied, offset, or chosen by `?:`; a pointer field of a by-value aggregate parameter that the function does not change; a view parameter, or a copy of it (see [Views](#views)); or what a call returns for a `lifetimebound` parameter given exactly the parameter (see [Lifetimebound](#lifetimebound)). |
| `opaque` | The operand is computed from the parameter in some other way. |
| `contract` | A Bounds obligation inside a `[[clang::unsafe_buffer_usage]]` function. |
| `into` | A store into `this` (fields, or what fields hold by value), from setters and member initializers. |

What a call can decide about each kind:

- `argument`: a Lifetime obligation is decided if the argument is proven alive
  (`lifetime-safety`, `static-storage`, or the WebKit rules where they are in
  force), or, for a view, if what it views is. For a by-value aggregate (`f(Box{&x})`, or a local `Box b{&x}` that
  is only copied, `f(b)`), every pointer its fields are initialized with must
  be proven alive, null or static storage. An Escape obligation is decided if
  the argument points to static storage or is null. Nothing decides Bounds,
  Cast or Union at a call.
- `opaque`: nothing. The call is charged unless it forwards a parameter that
  the obligation depends on. Values loaded through a parameter, values that
  depend on several parameters, and lambda captures are opaque. So are a
  Lifetime obligation in a coroutine or in a function that may end the object
  first, every escape below the outer level, what an unannotated call returns,
  and fields of parameters that are not aggregates, or that the function
  changes.
- `contract`: the Safe Buffers Bounds obligation at each call already charges
  for it.
- `into`: `own-storage`, when the call's object is a local or a temporary.

When the argument of a call *forwards* a parameter of the caller, whatever the
call does not decide is exported by the caller in turn. Every chain of
forwarding calls counts. So
`int g(int *p) { return deref(p) + deref(p); }` costs its callers two Lifetime
obligations, as `*p + *p` would.

For `this`, only Cast, Union and Into obligations are exported. The lifetime of
`this` is charged where the call names the object (the dereference in
`p->f()`). The exception is a view of the scored code: its const member
functions export the Lifetime obligations of what they dereference through
the view's pointer fields (see [Views](#views)).

### Calls whose callers are not all known (fallbacks)

| Charge | When | Counted |
|---|---|---|
| `body-fallback` | Some calls of the function are not visible. | always |
| `api-fallback` | Code outside the link unit may call the function (`External` visibility). | only where `open_api` says the API is open |
| none (dead) | Nothing can call the function. | — |

A fallback charges, at the definition, everything that a call that knows
nothing would be charged. Fallbacks are charged *in addition to* the known
calls.

- A function gets a `body-fallback` when its address is taken, it is `main`,
  it overrides a method declared in system code, system code calls it, it is a
  lambda that is not called immediately, or it is in a virtual family with a
  member pointer to it.
- An `api-fallback` also covers one Null obligation for each `_Nonnull`
  parameter that the body relies on, and for each exported `_Nonnull` global
  or field.
- A function is dead when it is internal or discardable (inline, implicit
  instantiation), its address is not taken, and nothing reaches it from outside
  its call-graph SCC. No exported obligation is charged for it. Its body
  obligations still count.

### Virtual, indirect and unresolved calls

- **Virtual calls** are charged what the worst defined method of the override
  family exports, as if that one method were inlined. The worst method is the
  one that would bring the call the most obligations: those the arguments
  discharge or trap do not count, and what the call forwards to its caller
  counts like what it is charged. A method's cost includes its own virtual
  calls charged their worst method.
  - **Counted, not weighed.** The analysis counts obligations because the
    weights belong to the report, and the choice also decides what the callers
    inherit through forwarding. With uneven weights the chosen method can
    therefore cost fewer points than another one.
  - **Choices that callers could undo.** The method chosen must stay the worst
    whatever is decided later: the Lifetime, Escape and Into obligations that
    the call forwards to its caller may be discharged by the caller's callers
    (static storage, the lifetime analysis), and a conditional mechanism in
    force (WebKit rules) may discharge the Lifetime obligations of what the
    call passes. If no method brings at least as much as every other one in
    every such case, the call is charged the sum of what every method
    exports, as before. So the score of a forwarding chain is never below
    that of the same code inlined.
  - **Recursion.** A virtual call that may come back to its caller is charged
    the sum too, because the recursion may dispatch to a different method each
    time. The analysis treats every virtual call as reaching every method of
    its family when it decides this: if some method of the family is in the
    caller's call-graph SCC, so built, the call is charged the sum. This may
    over-charge a call whose recursion only some other method makes.
  - **Ties** go to the method defined first (by path, line and column), then
    by name, so the choice does not depend on the link order. Specializations
    of one template share their definition and name: when they also bring the
    same obligations, the score does not depend on which is chosen, but the
    method the charge records, and so the attribution, may depend on the link
    order.
  - **Allowlists.** An allowlist entry for the callee the call names covers
    the charge only if it also covers every method of the family, not just
    the one chosen.
  - **Where to see the choice.** The analysis result records the chosen method
    on the charge (`override`), and the heat map traces the charge to that
    method's obligations. The report itself lists no individual call charges.

  This assumes that the link unit has every overrider.
- **Indirect calls** go through a function pointer, a member-function pointer,
  a block, or `std::function`-like type erasure. Each costs the
  `indirect_call.base` weight. For each argument, and for each level of
  indirection of that argument, the call is charged one Lifetime, one Bounds
  and one Escape obligation of the caller. Levels count pointers, references,
  views, fields of what the argument holds, and what a conversion to `void *`
  hides (`void *` counts as one level). A reference argument is charged only
  the Escape obligation. A null pointer constant passes nothing. These are
  ordinary obligations: the outer level can be decided (static storage, the
  lifetime analysis, WebKit rules), and they are exported if the argument
  depends on a parameter. A `noescape` in the callee's type decides the Escape
  obligation of the outer level of its argument (`unchecked-annotation`) when
  the call names the variable, parameter or field holding the pointer
  (through `*` and `.*`); a call through another expression (a call result,
  an array element) gets no credit.
- **Unresolved calls** are direct calls of a non-system function that the link
  unit does not define, and virtual calls whose family has no definition.
  They are charged like indirect calls, without the base weight for direct
  calls. A `noescape` on a parameter of the declaration the call names decides
  the Escape obligation of the outer level of its argument. The translation
  unit records these obligations conditionally
  (`if_unresolved`). The whole-program step charges them only if no reachable
  function is defined in the link unit; otherwise the callee's exports apply,
  and its own `noescape` gives credit only if checked (see
  [Annotations](#annotations)).
  A `_Nonnull` or `returns_nonnull` result of such a callee (or of an indirect
  call whose function type declares it) is one Null obligation at the call,
  since no return of the callee converting to it is charged. It is decided by
  trusting the declaration (`unchecked-annotation`), except for an indirect
  call that names nothing holding the pointer.
- A cast or union read inside an unknown callee belongs to the callee. It is
  not charged at the call.

### Escapes

A pointer, or an object holding pointers (a view, a struct, a closure, a
block), escapes when it is stored somewhere that outlives the call: a global
or thread-local variable, through a pointer or reference, the heap (`new`), an
exception, a coroutine frame, or a system function that keeps it. The system
function models are `push_back`/`insert`/`reset`-style members,
`lifetime_capture_by`, algorithms with output ranges, smart pointer adoption,
`std::thread`, `dispatch_async` blocks, `pthread_create`, and a few others.
One Escape obligation is created per level of indirection. The outer level is
decided if the value points only to static storage or is null. Escapes that
depend on a parameter are exported.

Returning a pointer is not an escape. Returning a closure that captures a
local by reference is one escape per such capture.

### Nullability

A pointer declared `_Nonnull` (or a `nonnull` parameter, or a
`returns_nonnull` function) moves the Null obligation of dereferencing it to
the places where values are converted to it: arguments, initializations,
assignments, returns and casts. Each conversion is a Null obligation of the
code that converts. `known-non-null`, `flow-nullability` or a trapping
nullability sanitizer can discharge it. Some operations are always charged a
Null obligation that nothing discharges:

- zero- or default-initializing a `_Nonnull` pointer;
- alias conversions that lose a nested `_Nonnull` (`int *_Nonnull *` to
  `int **` or `void *`);
- letting a function whose parameters it trusts escape (for example, taking
  its address).

**Across translation units**: each contributor records how it sees the
nullability of the external declarations it uses, at every level of
indirection. If two translation units see a declaration differently, the
whole-program step treats it as inconsistent. Every Null verdict that relies
on it becomes unsafe, and one Null obligation is charged at each declaration
that claims non-null.

### System code

The analysis does not score system code: the standard library, the SDK and
the compiler's headers. It trusts them as a library and models them where they
are used (preconditions, hardening checks, what they store, what they call
back, the casts they hide). A file is system code only if its real path is
under a *system root*:

| Kind | Root |
|---|---|
| `sysroot` | `-isysroot` or `--sysroot` (not `/`) |
| `builtin` | `<resource dir>/include` |
| `toolchain-libcxx` | the toolchain's `include/c++/v1` |
| `driver` | the driver's `-internal-externc-isystem` directories (for example, `/usr/include` on Linux) |
| `given` | `--ssaf-unsafety-system-root=<dir>` |

`#pragma clang system_header`, `-isystem`, and line markers do **not** make
code system code. Files without a real path (made up by a VFS overlay or
`-remap-file`) are scored. A function that a system header declares and the
translation unit defines is project code. One that the translation unit does
not define gets the library model, even if the link unit defines it.
Baselines compare roots by kind and path.

### Annotations

- **Checked annotations.** `noescape` on a parameter of a definition in the
  link unit gives credit only if all of the following hold:
  - `-Wlifetime-safety-noescape` is enabled at the declaration;
  - the analysis ran on the definition and reported nothing;
  - the score itself sees no definite escape of the parameter.

  Across copies, a violation in any translation unit withdraws the credit.
  Otherwise, a check in any translation unit grants it. When trusted, the
  escapes of the parameter's own value are charged in the body (and at calls
  that forward it) instead of at its callers. Unchecked or violated
  annotations are listed as untrusted (`fired`, `violated`, `disabled`,
  `not-analyzed`), and their escapes stay exported.
- **Outside the link unit.** An annotation of code that the link unit does not
  have cannot be checked. Since the score is an estimate, it is trusted, and
  every such annotation is listed as trusted, with the declaration, its
  location, the annotation kind and the obligations and points it discharges,
  aggregated per declaration and kind. Code outside the link unit is a
  function the link unit
  does not define (the declaration the call names), a virtual call none of
  whose overriders it defines (the method the call names), and what a pointer
  to a function, a member function or a block may point to (the variable,
  parameter or field holding the pointer that the call names; there is no
  credit for a call through any other expression). Functions are listed as
  `outside-link-unit` ("unchecked (outside the link unit)" in text), what
  holds a pointer as `callee-unknown` ("unchecked (callee unknown)"). The
  credit:
  - `noescape` on a parameter: the Escape obligation of the outer level of the
    argument (the pointer itself, or the object a reference designates, not
    what it points to), unless static storage already decides it;
  - `_Nonnull` or `returns_nonnull` on the result: the Null obligation of the
    call.

  The credit of an unresolved call applies only if the whole-program step
  finds no definition: once the link unit defines the function, its own
  annotations are checked annotations. `_Nonnull` parameters of such callees
  still charge the callers' conversions, which is what they ask of callers.

  Trusting the type of a pointer to a function still leaves every function it
  may point to charged:
  - A function converts to a pointer whose type declares a parameter
    `noescape` only if its own type declares it too: the types must match,
    and an explicit cast that forces it is a Cast obligation.
  - A function whose address is taken is charged its own escapes, at its
    definition (its body fallback, or its body if a checked `noescape` keeps
    them there).
  - A function converts to a pointer whose result is `_Nonnull` only if it
    declares the result non-null too, and then each of its returns is a
    conversion that is charged; otherwise the conversion is one Null
    obligation, charged once.
- **`lifetimebound`.** Credited as described in
  [Lifetimebound](#lifetimebound): checked on definitions in the link unit,
  trusted unchecked outside it.
- **No credit.** `lifetime_capture_by` is read only on system functions, where
  it adds escapes; on a function outside the link unit it would ask nothing
  more of the caller than the Escape obligations an unresolved call already
  charges.
- **Paid by conversions.** `_Nonnull`, `nonnull` and `returns_nonnull` (see
  [Nullability](#nullability)).
- **Owner classes.** Trusted without a check, and listed in the report (see
  [Owner invariants](#owner-invariants)).

### Lifetimebound

The score is an estimate, and it credits `lifetimebound` as the lifetime
safety analysis uses it. The analysis propagates the borrows of the arguments
of a call for `lifetimebound` parameters (or of its object, for a method
declared `lifetimebound`, including libc++'s `_LIBCPP_LIFETIMEBOUND` and what
clang infers for the standard library) into the call's result. The score
takes the result to borrow only from those arguments; what it may borrow from
the other arguments is ignored. Then:

- A dereference of the result (`*pickp(&x)`, `*v.data()`, `s.c_str()[0]`),
  or of a local copy of it, is proven when the analysis proves the borrowed
  local storage alive there. Liveness is the analysis's: it warns when the
  storage has ended (`r = pickp(&x)` in a scope that ends before `*r`), and
  then there is no credit. A call is also trusted not to end the object it is
  given for such a parameter, since its own result would dangle at once. It
  may still invalidate what the object owns (a container that grows), so
  every other borrow of the object made before the call stops being proven
  there: in `int *a = grow(v); grow(v); return *a;` (and in a loop calling
  `grow(v)` again before using the previous result), `*a` is not credited. A
  proof relying on the annotations of more than one callee gets no credit,
  nor does one whose call is given an argument whose use the analysis
  reports, and nothing relying on the annotations proves an argument of a
  call.
- A call that returns such an argument, which is exactly a parameter of the
  caller, is an `argument` export of that parameter. So a cast helper
  `template <class T> T *as(void *p [[clang::lifetimebound]])` costs what the
  inline `static_cast<T *>(p)` costs: `as<Foo>(a)->x` is decided at the call
  of the caller by what it passes for `a`. Without the annotation, the export
  is `opaque` and charged at that call. Annotating such helpers gives the
  credit.

Whether the annotations are trusted:

- For a function the link unit defines: only if they are checked on its
  definition. No warning checks that the result borrows only from the
  annotated parameters, so all of these must be enabled at the definition
  and silent, in some translation unit that defines it:
  `-Wlifetime-safety-lifetimebound-violation` (the annotated parameter, or
  the object, is returned), `-Wlifetime-safety-suggestions` (no other
  parameter, nor the object, is returned without the annotation), and
  `-Wlifetime-safety-return-stack-addr` (no local storage is returned).
  `-Wlifetime-safety-all` enables them. They do not see what the analysis
  does not model: a returned global, what a parameter points to, or the
  result of an unannotated call. Nor do they see a function that returns the
  annotated parameter on some paths and a global, a `new` allocation or an
  unannotated field on others: only returning an unannotated parameter or
  local storage is reported. Every `lifetimebound` of the definition must
  be checked; a definition that does not declare it (the annotation is only
  on a declaration its translation unit does not see) gives no credit.
- For a function the link unit does not define, and for system code
  (libc++): trusted unchecked, as other
  [annotations outside the link unit](#annotations).

The report lists each annotated function once (kind `lifetimebound`, at its
first annotation): trusted (`checked`, or `unchecked (outside the link unit)`)
with the obligations its annotations discharge, or untrusted with why
(`disabled`, `fired`, `not-analyzed`). An untrusted proof is unsafe, and an
untrusted `argument` export is `opaque`. The credit of an `argument` export
that the callers decide is reported where it is decided (`lifetime-safety`
at the call), not with the annotation.

### Views

A *view* is a class annotated `[[gsl::Pointer]]`. Clang infers the
annotation for `std::span`, `std::basic_string_view` and the iterators of the
standard containers. A view refers to elements it does not own, as a pointer
does, so accessing an element through a view has the Lifetime obligation that
dereferencing a pointer has. Replacing `p[i]` by `s[i]` changes the Bounds
obligation (which libc++ hardening may trap), not the Lifetime obligation.

These are accesses through a view of the system library:

- `operator*` and `operator[]` of a view, and its `operator->` when its
  precondition is charged (that of a library iterator; otherwise the member
  access dereferences the pointer it returns, and is charged as such);
- `front`, `back` and `at` of `std::span` and `std::basic_string_view`
  (`at` checks the bounds, not the lifetime).

A range-based `for` over a view (`for (int x : s)`, of any
`[[gsl::Pointer]]` type, a parameter too) is one access through the view,
charged at the `:`, as the `s[i]` written in an index loop is. A range-based `for` over an owner (an array, a
`std::vector`, a `std::string`) accesses the owner's own elements and is not
charged.

`data()`, `begin()` and the like are not accesses: they return a pointer or
an iterator, and dereferencing that is. An access has no Null obligation: an
empty view may hold a null pointer, and the Bounds obligation of accessing
an empty view covers it.

The Lifetime obligation is decided as for a pointer dereference:

- `lifetime-safety`: the analysis proves the view where the access uses it.
  The view is a local variable that is only copied, or that only const member
  functions of the library are called on (which neither change it nor end
  what it views), a temporary, or what a call returns. The view must be built
  by a copy or by a constructor of the library view (`std::span<int> s = a;`,
  `std::span<int> s = v;` for a local array or container), or be a braced
  list of one pointer: those view exactly what they are given. A view
  assigned to is not proven. The access of a range-based `for` is proven
  when what the view borrows where the loop reads it is alive at every
  iteration: iterating with the library's iterators ends nothing, but a call
  in the loop given an element (or the container) may end it.
- `lifetimebound`: the view is (or was copied from) what a call returns for
  `lifetimebound` arguments, as a `std::string_view` converted from a
  `std::string` (libc++'s conversion is `lifetimebound`), or what `begin()`
  returns.
- exported: a view parameter (passed by value) that is only copied or given
  to const member functions is the parameter's, as a pointer parameter is: an
  `argument` export. So is a library view constructed from a pointer
  parameter (`std::span<int> s(p, n)`). A call decides it by what it passes:
  `lifetime-safety` for a view of a live local array or container,
  `static-storage` for a view of a string literal or a global array
  (`at(G, 1)`, `first("abc")`). As for a pointer dereference, there is no
  static-storage credit at the access itself. A view that is an aggregate
  (a project struct of pointers annotated `[[gsl::Pointer]]`) is also decided
  as an aggregate is (see
  [Fields of by-value aggregates](#fields-of-by-value-aggregates)): every
  pointer of the braced list is proven, null or static storage.
- A call given a view of elements it may change by value (`std::span<int>`)
  may end what the view views, as a call given a pointer to non-const may.
  One given a `std::string_view` or a `std::span<const T>` ends nothing, as a
  pointer to const.

A view of the scored code (a class of the project annotated
`[[gsl::Pointer]]`) is scored in its member functions. In a const member
function, a dereference of a pointer field the class declares (`p[i]` in
`int &operator[](size_t i) const { return p[i]; }`), or an access through a
view field, is about what the view views where the function is called: its
Lifetime obligation is an `argument` export for the object. Each call is
charged it unless it proves the view, or forwards a view parameter whose
const member functions alone are called. A non-const member function may
change the view first: its dereferences are charged once, in its body. The
limits:

- Such a view is proven at a call given it by value when it is a braced list
  of one pointer (`twice(View{a})` for a local array `a`), or a copy of a
  proven view. One built by a constructor of the project is not proven: the
  analysis does not know what such a constructor makes it view. Nor is a
  local variable of such a view at the calls of its member functions, which
  may end what it views.
- A const member function calling another one on the same object
  (`(*this)[0]`) is charged what the callee exports at that call, once,
  rather than exporting it to its own callers.
- A const member function is trusted not to change the view unless the
  class has a mutable field.

What is not charged, or not proven:

- `std::ranges` views (`std::views::take`, `std::ranges::subrange`...) and
  `std::mdspan` are not `[[gsl::Pointer]]`: accessing through them is not
  charged.
- A local variable of a view of the project is never proven.
- A view assigned to is never proven, even from itself
  (`s = s.subspan(1); s[0]`).
- A view passed by `const` reference (`const std::span<int> &`) is charged
  at the callers even for a live local: only views passed by value are
  decided at calls.

### Fields of by-value aggregates

A pointer field read from a parameter of aggregate type passed by value (a
struct without bases or constructors), which the function does not change,
is the parameter's: `int unbox(Box b) { return *b.p; }` exports the Lifetime
obligation as an `argument` export of `b`. A call decides it when every
pointer the fields of its argument are initialized with is proven alive
(or is null or static storage): a braced list (`unbox(Box{&x})`), or a local
variable initialized by one that is only copied into by-value arguments, or
has its fields that hold no pointers read (`Box b{&x}; unbox(b);`). So
`unbox(Box{&x})` costs what `unbox(int *)` with `unbox(&x)` costs. As for a
pointer argument, a call given such an aggregate may end what its pointers
point to: a later use of the same local is not proven. Only the call decides:
a dereference of `b.p` written inline in the function holding `b` is not
proven.

### Owner invariants

A class annotated `[[gsl::Owner]]` or `SWIFT_SELF_CONTAINED` (on the class
itself, or on the template it instantiates) is trusted to keep its own pointer
fields valid. In its non-static member functions, the Null and Lifetime
obligations of `this->p` (`*p`, `p->m`, `p->*m`, `p->f()`) are discharged.
The Null obligation of dereferencing the class's own `std::unique_ptr` or
`std::shared_ptr` field `m` (`*m`, `m->f()`, `m.operator*()`, and `m[i]` of a
smart pointer to an array) is discharged too, and so are the Null and Lifetime
obligations of `m.get()->f()` and `*m.get()`. A smart pointer's dereference has
no Lifetime obligation, and the Bounds obligation of `m[i]` stays. Library
hardening that traps a null smart pointer is preferred, and so is a null check.
A `std::unique_ptr` whose deleter names a fancy `pointer` type is not credited.
The following are excluded:

- constructors, destructors, coroutines, lambdas and blocks;
- derived classes (also through a using-declaration), and fields of other
  objects;
- `p[i]` and `*(p + 1)` of raw pointer fields, elements of arrays of smart
  pointers (`a[0]->f()`), and fields of anonymous struct or union members;
- classes in system code;
- a field that the member function may make null or release, anywhere in its
  body (including its lambdas and blocks, in any order): `p = nullptr`,
  `m = {}`, `delete p`, `free(p)`, an explicit destructor call, `m.reset()`,
  `m.release()`, `swap`, `std::move(m)`, or `std::exchange(m, ...)`. What other
  functions do to the field is not seen.

A non-null value assigned in the same function, such as
`m = std::make_unique<T>()`, `m.reset(new T)` or `p = new T`, is proven by
`known-non-null` instead, until something might change the field again.

The report lists every owner class with its credit. A Null obligation that a
null check discharges (`known-non-null`, as in `p ? *p : 0` or `if (m) m->f()`)
does not credit the class; for a raw pointer field, the class still discharges
the Lifetime obligation.

### Deduplication

A body obligation is keyed by (file, line, column, macro expansion chain,
ordinal, category). If several translation units or instantiations have the
same key, the obligation is counted once with its worst verdict. Calls and
fallbacks are deduplicated in the same way. Linking merges summaries, so the
result does not depend on link order.

## Invariances

The score is designed to stay constant under the transformations below. The
notes after the table give the exceptions.

| Transformation | Invariant? |
|---|---|
| Reformatting, renaming, reordering declarations | Yes |
| Splitting or joining expressions, introducing locals (`int *q = p;`) | Yes, in general |
| Moving code to another file or translation unit of the same link unit | Yes |
| Number of translation units that include a header | Yes, with exceptions |
| Number of template instantiations | Yes, with exceptions |
| Macro versus hand-expanded code | Yes |
| Outlining into a helper, or inlining a helper, for caller-only categories | Yes, with [exceptions](#exceptions-to-outlining-invariance) |
| Outlining or inlining for callee-checkable categories | **No, by design** |
| Link order, merge order | Yes |

- **Reformatting and renaming.** Keys contain locations, but counts do not
  depend on them. Allowlist and `open_api` patterns match names and paths, so
  renaming can move code in or out of an entry.
- **Splitting expressions.** A local copy keeps the parameter's identity. A
  dereference proves the pointer non-null for later uses, so the second `*p`
  has no unsafe Null obligation in both forms. Flow-sensitive credits
  (`known-non-null`, `lifetime-safety`, `flow-nullability`) may differ if the
  split changes the control flow, for example by moving code into a loop.
- **Moving code between translation units.** Unresolved-call charges depend
  only on whether the link unit defines the callee. All translation units must
  use the same flags; otherwise the worst verdict wins, and the report warns
  about differing system roots.
- **Translation units including a header.** Copies are deduplicated by key,
  and inline and internal functions in headers are charged once. A
  translation unit that sees a `_Nonnull` declaration differently makes it
  inconsistent (increase). A translation unit that checks a `noescape`
  annotation when the others do not makes it trusted (decrease, by design: the
  copies are the same code).
- **Template instantiations.** Body obligations are keyed by the pattern's
  location, with the worst verdict across instantiations. Exports are charged
  per call site, not per instantiation. Implicit instantiations are
  discardable and have no API fallback. With an open API, each *explicit*
  instantiation definition is an external function with its own API
  fallback, so N explicit instantiations cost N fallbacks.
- **Macros.** Each expansion counts, as each hand-written copy would. A macro
  used inside a template counts once per expansion site, not per
  instantiation. In a macro defined in a system header, warning-gated analyses
  give no credit.
- **Callee-checkable categories.** `deref(p) + deref(q)` costs 1 Null, while
  `*p + *q` costs 2. The check belongs in the helper.
- **Link order.** Merging is order-independent, and the lit tests diff both
  orders.

### Exceptions to outlining invariance

Exports follow chains of forwarding calls, and each chain counts. The known
exceptions for caller-only categories are:

- The lifetime of `this` is charged where the call names the object, not for
  each dereference through `this`.
- Recursion: a call inside a call-graph SCC is charged in full (except what a
  self-recursive call forwards). It is not propagated around the cycle.
- An uncalled internal helper is dead and exports nothing. An external helper
  with no caller in the link unit is charged only through its API fallback,
  which a closed API does not count.
- Passing a pointer through a non-const reference (`fwd(q)`) stops
  forwarding, so the helper's obligations are charged at that call. This is an
  over-charge.
- A store into `this` is an Into export that a local object decides. A free
  function `set(local, p)` storing through a reference is charged as an
  escape. This is an over-charge.
- Default arguments are charged once, where they are written, not at each
  call.
- A helper returning what it is given (`as<T>(p)`) without `lifetimebound`
  makes what it returns opaque: its dereferences in the caller are charged at
  the caller's calls even when the inline form is decided there. Annotating
  the helper (checked) removes the difference.
- A pointer field of a by-value aggregate is decided at a call
  (`unbox(Box{&x})`), but a dereference of the field of a local aggregate
  written inline (`Box b{&x}; *b.p`) is not proven: the outlined form costs
  less. A proof relying on the `lifetimebound` of two callees
  (`*pickp(other(&x))`) is not credited, while each alone is.
- Blocks are not functions of their own. Their obligations are charged to the
  enclosing contributor, without flow-sensitive credits, and they export
  nothing. Lambdas are functions of their own and follow the rules above.
- A const member function of a view of the project that calls another one on
  the same object is charged the callee's accesses at that call, once, not at
  each of its own calls (see [Views](#views)).
- A byte-copy helper whose destination parameter is `void *`
  (`void cp(void *d, const void *s, size_t n) { memcpy(d, s, n); }`) hides the
  destination's type: `cp(&p, &l, sizeof p)` costs no Cast, while
  `memcpy(&p, &l, sizeof p)` written inline costs one. See
  [Byte copies that are not charged](#byte-copies-that-are-not-charged).

## What increases the score

- New unchecked operations from the categories above, especially raw pointer
  arithmetic, casts out of `void *`, union reads, and stores of pointers into
  globals, fields of non-local objects, or heap objects.
- New calls to helpers that export obligations. Each call is charged.
- New indirect calls (function pointers, `std::function`, blocks) and calls of
  functions outside the link unit. Each argument level costs Lifetime, Bounds
  and Escape.
- Taking the address of a function, passing it or a functor to system code,
  or letting a lambda escape. Each adds a body fallback that charges the
  function's exports at its definition, on top of the known calls.
- Inconsistent nullability between translation units.
- Losing a credit: a disabled warning (`-Wno-lifetime-safety`), removing a
  sanitizer or hardening, a file added to a WebKit expectations file, or a
  `noescape` annotation that becomes violated or unchecked.
- Configuration changes: an opened API, higher weights, or removed allowlist
  entries or exclusions.

## Legitimate reductions

| Change | Why it is real |
|---|---|
| Local checks (`if (!p) return;` on locals, fields, globals or smart pointers, bounds checks before indexing) | `known-non-null` or `constant-index` proves the obligation. |
| `_Nonnull` with conversions that are proven or checked | The Null obligation moves to conversions. They are free only where they are proven non-null, or where a trapping nullability sanitizer checks them. |
| References instead of nullable pointers | A body is charged neither a dereference nor indexing of a reference parameter. The risk moves to where the reference is formed (`*p` at the caller) and where it escapes. |
| `std::unique_ptr` / `std::shared_ptr` instead of raw owning pointers | A dereference is a Null precondition with no Lifetime obligation. It is trapped where the library's implementation checks it. |
| Typed APIs instead of `void *` (templates, typed callbacks, `dynamic_cast`, `std::variant`) | They remove Cast and Union obligations. These are never discharged at calls, so typing the code is the only way to remove them without an allowlist entry. |
| Hardening, bounded iterators, trapping UBSan, `-ftrapv` | Undefined behavior becomes a crash (trapped). |
| Safe Buffers adoption (`std::span`, hardened containers instead of pointer arithmetic) | Raw Bounds obligations become hardened preconditions (trapped). The Lifetime obligations stay: an access through a view has one, as a dereference has. The opt-out pragma does not help: the operations stay unsafe. |
| `-Wlifetime-safety` enabled, and checked `noescape` | Proven-alive local pointers are discharged. Checked `noescape` keeps escapes in the body instead of at every caller. |
| Checked `lifetimebound` on helpers that return what they are given | What they return is proven alive where what it borrows is, and the helper costs what the inline code does. |
| WebKit SaferCpp rules (`RefPtr`/`Ref` guardians, `CheckedPtr`) with the checkers running | Lifetime is discharged (ref-counted) or trapped (checked), where the family is in force. |
| Owner annotations on classes that really own their pointer fields | `owner-invariant`. Trusted, so reviewers should audit the listed classes. |
| Deleting dead code | Its body obligations disappear. Its exports were not charged anyway. |
| Static storage for long-lived data | Lifetime and Escape of the outer level are discharged. |

## Reductions to audit

Each of these changes is visible in the report, in its fingerprints, and in a
delta against a baseline (see
[Reading the report](UnsafetyScore.md#reading-the-report)).

| Change | Where it shows |
|---|---|
| Allowlist entries added or widened | The Allowlist section, the `allowlist` fingerprint, attribution "allowlist" |
| `exclude` patterns | The Excluded section, "excluded penalty", attribution "exclude" |
| `open_api` closed or narrowed | `not-counted` cells, `exported API:` in the header, attribution "open_api" |
| `conditional` families added, or excluded files or expectations removed | `conditional mechanisms in force`, counterfactuals, attribution "conditional" |
| Weights lowered | "the weights changed", attribution "weights" |
| Owner annotations added | "Owner invariants (trusted)", "Trusted annotations" |
| `noescape` annotations | "Trusted annotations" or "Untrusted annotations (credit withdrawn)" |
| `lifetimebound` annotations | "Trusted annotations" as `checked` or `unchecked (outside the link unit)` with their credit, or "Untrusted annotations (credit withdrawn)"; the `lifetimebound` credit in JSON |
| `noescape`, `_Nonnull` or `returns_nonnull` on declarations outside the link unit (undefined functions, function pointer types) | "Trusted annotations" as `unchecked (outside the link unit)` (undefined functions) or `unchecked (callee unknown)` (pointer types) with their credit; the `unchecked_annotation` credit in JSON |
| System roots | The `system roots` line, warnings, attribution "environment" |
| Analysis version | "the analysis changed (version N)", attribution "analysis" |

Notes:

- **Allowlist.** The section lists the entities each entry matches and the
  credit for each entry. Prefer a narrow name and a `file`.
- **Conditional families.** The credit assumes that the WebKit checkers run
  and stay silent on those files.
- **Owner annotations** (`[[gsl::Owner]]`, `SWIFT_SELF_CONTAINED`) appear in
  "Trusted annotations" as `owner ... unchecked`. The delta does not attribute
  owner credit separately: it counts as code.
- **Annotations outside the link unit** are trusted without any check: anyone
  can declare an external function or a function pointer type `noescape` or
  `_Nonnull`. Each is listed per declaration, with what it discharges. The
  delta does not attribute their credit separately: it counts as code. Defining
  the function in the link unit replaces the trust by the checked annotation
  of its definition.
- **System roots** (`--ssaf-unsafety-system-root=`, a different `-isysroot` or
  resource directory). The report shows one line per distinct set of roots,
  warns about differing sets, and reports "the environment changed" in the
  delta (roots compared by kind and path, so moving the SDK or the checkout
  counts too). A given root that points into the project trusts project code.
- **Suppressions** (`#pragma clang unsafe_buffer_usage`, `[[clang::suppress]]`)
  do not reduce the score. Disabling a warning only withdraws credit.

Use `--baseline-config` to score the current result also under the
baseline's configuration. This makes the configuration/code split exact
instead of estimated.

## Known limitations

### Over-charges

- Callee-checkable obligations are charged in the body even if every caller
  passes valid values.
- Flow-insensitive parameter tracking: anything other than copies, offsets,
  `?:`, `std::move`/`std::forward`, unchanged fields of by-value aggregates
  and `lifetimebound` results makes an export opaque.
- The callees a `lifetimebound` proof relies on are found flow-insensitively:
  a local pointer that once held the result of such a call relies on its
  callee for every dereference.
- A function that may end an object anywhere makes Lifetime exports opaque.
- A lambda stored in a variable is assumed to escape, which adds a body
  fallback.
- A sanitizer that checks dereferences of a `_Nonnull` parameter in the callee
  does not discharge the conversion at the call.
- An inconsistent nullability declaration is charged twice: once for each
  relier, and once at the declaration.
- Out-parameters (`*out = q` into the caller's local) are charged as escapes.
- No lifetime or nullability flow credits inside blocks.
- In a translation unit with errors, Sema does not run its analyses. Their
  credits (lifetime safety, `noescape` checks) are withheld.
- A byte copy from a derived object into its base, or from `const T *` into
  `T *`, counts as a copy between different types.
- A view built by a constructor of the project, a local variable of a view of
  the project, and a view assigned to are never proven, nor is an access
  through a pointer to a view (`p->front()`). A view parameter assigned to,
  or given to a non-const member function, makes its exports opaque.

### Under-charges and trust assumptions

- **Code outside the link unit.** With a closed API, callers outside the link
  unit are trusted. The analysis assumes that the link unit has every
  overrider of a virtual method it defines.
- **Separately scored libraries double count.** A library's calls into
  another library that is not in its link unit are charged per argument (as
  unresolved calls), and the other library is charged its own exports when
  scored. Totals summed across separately scored libraries therefore count
  the boundary twice. Compare libraries individually, or score them in one
  link unit.
- **System code** is trusted, including its nullability declarations (also
  those only `_Nonnull` by instantiating a template with a `_Nonnull` type),
  which are not compared across translation units, and what values its
  constructors build. A system function the link unit defines is still
  modeled as the library. The views of the standard library are trusted to view
  exactly what they are constructed from, and their const member functions
  to change nothing and end nothing.
- **Views**: a const member function of a view of the project is trusted not
  to change the view unless the class has a mutable field.
- **Objective-C**: message sends are not calls, methods export nothing, values
  read through Objective-C method parameters are not trusted non-null,
  Objective-C object pointer casts are not Cast obligations, and an
  Objective-C++ translation unit never checks `noescape`.
- **Static initialization order** is not modeled. A dynamically initialized
  `_Nonnull` global read by another translation unit's initializer may still
  be null.
- **`extern` `_Nonnull` variables** that no translation unit of the link unit
  defines are trusted without seeing their initialization.
- **Byte copies**: see
  [Byte copies that are not charged](#byte-copies-that-are-not-charged).
- **Library heuristics**: standard iterators are recognized by name (ending in
  `iterator` or `_iter`, in `std` or `__gnu_cxx`), and the preconditions of
  standard operations come from a hard-coded list. The system-store model
  guesses from parameter names and constness.
- **Other analyses are taken as they are**: what the Safe Buffers analysis,
  the WebKit checker rules and UBSan miss is not charged in their stead (for
  example, the Safe Buffers analysis does not see the specializations of a
  generic lambda defined in a function).
- **Escapes** are recognized syntactically. Escapes through unions, byte
  copies in loops, and storing `Derived *` into `vector<Base *>` through
  `emplace` may be missed.
- **Trusted without a check**: owner classes, annotations of code outside the
  link unit (`noescape`, and `_Nonnull` and `returns_nonnull` results, of
  undefined functions and of function and block pointer types, and
  `lifetimebound` of undefined and system functions), WebKit
  conditional mechanisms (they assume the checker run is clean outside the
  expectations files, and that what the checkers accept is alive), trapping
  sanitizers (every covered operation of the function), and hardening (decided from the system library's source
  as configured in that translation unit).
- **Not modeled at all**: iterator and reference invalidation,
  exclusivity and reentrancy, data races, and undefined behavior outside the
  categories above (for example, side-effect-free infinite loops).

### Byte copies that are not charged

The [byte copy rules](#byte-copies) see only the types of the arguments as
written at the call. These copies cost no Cast:

- a copy or set whose destination had its type erased before the call: stored
  in a `void *` or `char *` variable, or passed as a `void *` parameter of a
  helper (`cp(&p, &l, n)` in the
  [outlining exceptions](#exceptions-to-outlining-invariance)), even when the
  destination is later read as its original type without a cast;
- bytes copied with a hand-written loop, or with a library function that is
  not in the list.

The Bounds obligation of `__builtin_memcpy_inline` and
`__builtin_memset_inline` comes from `-Wunsafe-buffer-usage`, which does not
report them, so their calls cost no Bounds obligation. The nullability of
nested pointers copied by any byte copy is not modeled.

## Can the score be lowered without typing a `void *` code base?

Consider a code base that passes `void *` everywhere and casts back where it
uses the value. Each `static_cast<T *>(vp)` (or C-style cast, or implicit
conversion in C) is one Cast obligation:

- If the operand is a parameter, the Cast is exported. Each call of the
  function is charged one Cast, and nothing at a call discharges it, because
  the export does not record the target type. Wrapping the cast in a helper
  such as `template <class T> T *as(void *)` therefore costs exactly as much
  as writing the casts inline.
- A cast is never discharged by a mechanism. Only well-typed code (templates,
  typed callbacks, `std::variant`, `dynamic_cast` and other checked
  conversions that do not create a Cast obligation) removes it.
- Casting through `char *`, through `uintptr_t`, `reinterpret_cast<T &>`,
  `__builtin_bit_cast`, `std::bit_cast`, `std::start_lifetime_as`, the
  `shared_ptr` casts (except `dynamic_pointer_cast`), or a byte copy or set
  into an object of another type is still charged (see
  [Casts in the library](#casts-in-the-library)). Punning through a union is
  charged as Union.

The remaining routes are visible to reviewers:

- allowlisting the cast helper (the Allowlist section shows the credit and
  the functions it matches);
- excluding the files;
- closing the API (Cast exports of external functions that are not called
  inside the link unit are counted only with an open API);
- adding a system root that covers project code.

One route is **not** visible today: copying bytes into a destination whose
type was erased before the call (see
[Byte copies that are not charged](#byte-copies-that-are-not-charged)).
