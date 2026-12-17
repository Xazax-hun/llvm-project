# Unsafety Score Model

:::{WARNING}
The analysis is experimental and changes often. This page describes analysis
version 29 (`UnsafetyScoreAnalysisVersion`). The header comments of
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
| `lifetime` | Dereferencing a raw pointer. Accessing an element through a view (`s[i]`, `s.front()`, `*it`; see [Views](#views)). One per pointer-like argument of an indirect or unresolved call. | caller-only |
| `bounds` | Raw pointer arithmetic or indexing, unless the index is a constant inside the array. Element access of standard containers (`operator[]`, `front`, `back`, `pop_back`, `subspan`, ...). Arithmetic and dereference of standard library iterators. Operations that `-Wunsafe-buffer-usage` reports (`memcpy`, ...). Calls of system functions annotated `[[clang::unsafe_buffer_usage]]` (a function of the scored code so annotated is scored as any other, and its calls are charged what it exports: the annotation costs nothing more). One per pointer-like argument of an indirect or unresolved call. | caller-only |
| `cast` | A cast that the type system does not check (see [Casts](#casts)). | caller-only |
| `union` | Accessing a union member that may not be active (`u.i`, `p->s`, `u.*m`): one obligation per access, whatever was stored before, unless it is stored to (by `=`, or a trivial `operator=`, also to a part of it: `u.s.a = 1`). Reading it, copying it, binding a reference to it, taking its address, calling its member functions, a compound assignment and constructing an object in it all count. In C, only loads of values of a type that [may hold invalid values](#types-that-may-hold-invalid-values) count. | caller-only |
| `escape` | Storing a pointer, or an object that holds pointers, where it outlives the function. One per store (see [Escapes](#escapes)). | caller-only |
| `overflow` | Signed integer arithmetic that may overflow, after promotion. Under `-fwrapv`, which defines signed overflow to wrap, only `INT_MIN / -1` and `INT_MIN % -1` are left; reports note how many translation units use it. | callee-checkable |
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
- `bool`, and an enumeration whose underlying type is `bool`
  (`enum E : bool`);
- in C++, enumerations without a fixed underlying type. Their values are
  limited to the bits that their enumerators need. A scoped enumeration, an
  enumeration with a fixed underlying type (`enum E : int`), and every C
  enumeration have all the values of their underlying type (but `bool`);
- classes with a virtual table pointer (dynamic classes: virtual functions or
  virtual bases);
- arrays, structs and classes that hold any of the above, in a field or a
  base.

### Casts

A Cast obligation is created by a conversion that the type system does not
check:

- a pointer conversion between types that may not alias and do not have
  [the same representation](#same-representation), including `void *` to
  `T *`, explicit or (in C) implicit;
- an integer to pointer conversion;
- a base to derived conversion (`static_cast` downcast);
- reinterpreting a member pointer;
- `reinterpret_cast<T &>`, by the rules of the pointer conversion;
- casting away a qualifier, at any level, unless the explicit cast enclosing
  the one that removes it converts the pointer to an integer
  (`reinterpret_cast<uintptr_t>(const_cast<T *>(p))`) or to a type that keeps
  the qualifiers of the original (`reinterpret_cast<const U *>(const_cast<T
  *>(p))`): neither assumes anything that converting `p` itself would not;
- `__builtin_bit_cast` to a type that
  [may hold invalid values](#types-that-may-hold-invalid-values); between
  pointer types, by the rules of the pointer conversion (and of removing a
  qualifier). A bit cast to the type of its operand creates none;
- the library functions that hide one of these conversions (see
  [Casts in the library](#casts-in-the-library)).

These conversions do not create Cast obligations: `T *` to `void *`, conversion
to `char *`, `unsigned char *` or `std::byte *`, a signed or unsigned variant
of the same type, `dynamic_cast`, and Objective-C object or block pointer
conversions.

#### Same representation

Two types have the *same representation* if each is one of

- an integer type other than `bool` (`char8_t`, `char16_t`, `char32_t` and
  `wchar_t` included; not `_BitInt`);
- an enumeration that has all the values of its underlying type (see
  [Types that may hold invalid values](#types-that-may-hold-invalid-values));
- a trivially copyable, standard-layout structure without a base whose only
  member is one of these, of its size (`struct Latin1 { uint8_t value; }`);

and both have the same size and alignment: every bit pattern of one is a value
of the other. A pointer conversion between them (`char16_t *` to
`uint16_t *`, `Latin1 *` to `char *`) creates no Cast obligation when the
aliasing rules allow accessing one as the other: the type converted to (of
a structure, the one it wraps) is `char`, `unsigned char` or `std::byte`, or
one is the signed or unsigned variant of the other. A character type reads
any object, but the converse does not hold: reading a `char` object as a
`char8_t` or a `Latin1` is charged, or `E1 *` would launder to `E2 *` through
`char *`. A structure is accessed as
itself, as clang's type-based alias analysis sees it: not as another
structure (`Latin1 *` to `struct Byte { uint8_t value; } *`), and, through a
character member, only as a character type (`char8_t *` to `Latin1 *`, or an
enumeration of underlying type `uint8_t`, are charged). Otherwise (`char16_t` and
`uint16_t`, `long` and `long long`, an enumeration and its underlying type are
distinct types), the access is undefined behavior under the aliasing rules,
and the conversion is charged, unless the translation unit drops those rules
with `-fno-strict-aliasing` (the code generation option clang records as
`-relaxed-aliasing`; the driver keeps the rules by default but for MSVC
targets). Reports note how many translation units drop them.

Different sizes (`uint32_t *` to `uint16_t *`), `bool`, an enumeration without
a fixed type, floating-point types (`float *` to `uint32_t *`), and structures
of more than one member stay charged.

### Casts in the library

System code is not scored, so a cast inside a system function would be
invisible. The functions below are charged, at each call, the Cast obligation
of the conversion they perform, by the rules of that conversion. Like any cast,
it is exported when what it converts depends on a parameter. `std::bit_cast` in
a helper therefore costs the same as `__builtin_bit_cast` written inline.

| Call | Charged as | Charged when |
|---|---|---|
| `std::bit_cast<T>(x)` | `__builtin_bit_cast(T, x)` | `T` [may hold invalid values](#types-that-may-hold-invalid-values); between pointers, as the pointer conversion; never to the type of `x` |
| `std::start_lifetime_as<T>(p)`, `std::start_lifetime_as_array<T>(p, n)` | `reinterpret_cast<T *>(p)` | `T` may not alias what `p` points to, nor has [its representation](#same-representation) |
| `std::static_pointer_cast<T>(sp)` | `static_cast<T *>(sp.get())` | a downcast, or a conversion from `shared_ptr<void>` |
| `std::reinterpret_pointer_cast<T>(sp)` | `reinterpret_cast<T *>(sp.get())` | the types may not alias, nor have [the same representation](#same-representation) |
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
  `__builtin_memcpy_inline`.

The standard algorithms (`std::copy` and the like) are not: copying into a
byte pointer with them is rare, and copying into elements of another type
assigns them, which the type system checks.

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
| `known-nonzero` | discharged | div-by-zero |
| `constant-index` | discharged | bounds |
| `lifetime-safety` | discharged | lifetime |
| `static-storage` | discharged | lifetime and escape (outer level) |
| `own-storage` | discharged | `into` exports, escape (into the object, of what is reached only through it) |
| `fresh-allocation` | discharged | escape (of a fresh allocation) |
| `owner-invariant` | discharged | null and lifetime (of a field of `this`), lifetime (of what an object of an owner class keeps alive), escape (of a store of what owner classes own) |
| `unchecked-annotation` | discharged | escape (of an argument), null (of a result declared non-null), lifetime (of an invalidation by a `NODELETE` call) |
| `configured` | discharged | null (of a never-null smart pointer of the extraction configuration), escape (of what an `allocators` function returns) |
| `configured-trap` | trapped | null (of a trapped smart pointer of the extraction configuration) |
| `webkit-ref-counted` | discharged, conditional | lifetime |
| `webkit-checked` | trapped, conditional | lifetime |
| `webkit-retained` | discharged, conditional | lifetime |
| `webkit-borrow` | trapped | lifetime |
| `objc-arc` | discharged | lifetime, escape (of an Objective-C object) |
| `gc-managed` | discharged | lifetime (of an object of a `gc_managed_types` class of the extraction configuration) |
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
    address is never taken, and that a lambda or block captures only to
    read them (by copy, or by reference without assigning them). Only
    assignments change them; a call does not, nor does discarding them
    (`(void)p`, as `UNUSED_PARAM(p)` expands to). A smart pointer
    must also only be observed (`*`, `->`, `[]`, `get`, `bool`, comparisons).
    Calling `reset`, moving it, or passing it by reference makes it follow
    the next rule instead.
  - Values in memory: fields (`m` and `this->m` in a member function,
    `p->a`, `r.a` through a reference, `s.a` of a parameter passed by value;
    one field, not `p->a->b`), global and static variables, and other local
    variables. The check is forgotten at any call (except
    target-independent builtins that write no memory and return a value,
    and the observers of standard smart pointers listed above), destructor
    (a temporary's at the end of its full expression, but for a standard
    smart pointer), `new` or `delete`, inline assembly or atomic operation,
    and at any store but one to a local variable (which forgets what is
    rooted at it): a store to a field, a global, or through a pointer or a
    reference forgets every value in memory, whatever its type. That is
    coarse but simple: checking a pointer right before using it is
    credited. Volatile and atomic pointers, union members, and a
    `std::unique_ptr` whose deleter names another `pointer` type are not
    followed. Neither are values in memory in Objective-C functions where
    automatic reference counting releases objects.

  The member initializers of a constructor are analyzed before its body,
  in order (`A(T *p) : b(p->x), c(p->y)` charges one Null obligation). What
  each operand of `a && b` shows holds where the whole condition is true
  (and of `a || b` where it is false), also where the CFG joins the
  operands before the branch (`if (!(p && p->f()))`, a condition with
  temporaries to destroy), for local variables and parameters. The
  destructors of temporaries (but those of standard smart pointers, mostly
  moved from) forget values in memory at the end of their full expression;
  for a condition, before the branch, which then only tells about local
  variables and parameters. Code in lambdas, blocks, and default arguments
  is analyzed separately or not at all. Exceptions reset what is known. A
  check discharges the Null obligation of a smart pointer's dereference
  even where `hardening` would also trap it, and that of an owner's field,
  which `owner-invariant` would otherwise discharge.
- `known-nonzero`: the divisor of `a / b` or `a % b` (or `/=`, `%=`) is a
  local variable or parameter whose address is never taken, and which is
  only read or assigned (not incremented, not compound-assigned), and it is
  nonzero on every path to the division: after a check (`if (b)`,
  `if (b != 0)`, `if (!b) return;`, `b == 0 ? 0 : a / b`, `b > 0`, `b < 0`,
  either way round), after an earlier division by it, or after assigning it a
  nonzero constant or a variable known to be nonzero, and nothing assigned it
  since. Converting it to a narrower type (`char c = b;`) may give 0 and
  forgets that it is nonzero; widening it does not. An unscoped enumeration
  is an integer like any other. A variable a lambda or block captures is not
  followed, nor are other tests (`b >= 1`), fields, globals and array
  elements. A check wins over `sanitizer`. `INT_MIN / -1` stays an `overflow`
  obligation.
- `constant-index`: a constant index inside a known array bound.
- `lifetime-safety`: the lifetime safety analysis vouches for the pointer
  (or the view). See [Lifetime safety](#lifetime-safety). If the warning is
  disabled, this mechanism gives no credit.
- `static-storage`: the pointer only points to static storage, or is null;
  or the view, passed to a call, views only static storage (a string literal,
  a global array). So does the result of an immediate invocation (a
  `consteval` function or literal operator: the pointers of a constant
  expression only point to objects of static storage duration), and what a
  `static_storage_wrappers` function of the extraction configuration makes
  of static storage, and what is obtained from an object of a
  `static_storage_types` class, wherever the object is (see
  [The project's library](#the-projects-library)):
  `f("abc"_s)`, `g(unsafeSpan("abc"))`, `h(lit.characters())`. When what the argument points to
  holds no pointers either (`nullptr`, a string literal; for an immediate
  invocation, when no pointer of its type points to a type holding
  pointers, as a global `int *` may be changed), it also decides the
  `opaque` Lifetime and Escape exports of the argument (what the callee
  loads through it, or through the fields of an object passed by value):
  nothing reached through it ends.
- `own-storage`: the object of a call is a local variable or a temporary of
  the caller; or what a member function stores into its object is only
  reached through the object itself.
- `fresh-allocation`: what is stored is a fresh allocation (see
  [Escapes](#escapes)).
- `owner-invariant`: the pointer (or standard smart pointer) is a field of
  `this` in an owner class; or, for its Lifetime obligations, a pointer read
  out of an object of an owner class that is alive, as a dereference or as
  the argument of a call (see [Owner invariants](#owner-invariants)); or,
  for an Escape obligation, what is stored lets no pointer escape but what
  owner classes own (see [Escapes](#escapes)). The class is trusted, and
  the report lists it.
- `unchecked-annotation`: an annotation of code outside the link unit, which
  nothing can check, is trusted (see [Annotations](#annotations)); so is
  WebKit's `NODELETE` of a function the translation unit defines that frees
  no memory (see [Invalidation](#invalidation)). The report lists each declaration trusted
  with its credit.
- `webkit-ref-counted` and `webkit-checked`: the WebKit SaferCpp rules for
  ref-counted objects and for `CheckedPtr`-capable objects. They count only
  where the configuration puts the family in force. A dereference is decided
  where the checkers would report it (the object of a call they check) or
  where every origin of its pointer is one their rules accept; an argument of
  a call they check (for a pointer or reference parameter) is decided for the
  Lifetime obligations its callee exports. So is the argument of a guardian,
  which they do not check, as wrapping it is the protection they require: a
  constructor of the family's smart pointers as the checkers know them
  (`RefPtr(T *)`, `Ref(T &)`, `adoptRef`; `CheckedPtr(T *)`,
  `CheckedRef(T &)`), or a `guardians` function of the extraction
  configuration returning one of them (`protect(p)`, see
  [The project's library](#the-projects-library)), for that family only.
  Whatever the argument is: as the credit mirrors what the checkers do not
  check, it is the easiest one to game (`RefPtr(rawFromAnywhere())`), and
  the price of trusting the checkers' rules.
  `RefPtr e = dynamicDowncast<E>(p);` is charged the lifetime of `p` once, at
  the downcast. A dereference whose Lifetime obligation is exported (its pointer
  comes from a parameter) is not decided in the body: the checkers accept a
  parameter because they check the callers' arguments. What the checkers
  accept is trusted to keep the object alive, and
  `[[clang::suppress]]` changes nothing.
- `webkit-retained`: likewise for the "Unretained" checkers and RetainPtr
  (or OSObjectPtr), with what the checkers call retainable (their
  RetainTypeChecker, which learns the typedefs of the translation unit):
  - Core Foundation style types, in C++ files as in Objective-C++ ones: the
    typedef of a pointer to a struct declared `objc_bridge` or
    `objc_bridge_mutable` (`CF_BRIDGED_TYPE`: `CFStringRef`,
    `CFMutableDictionaryRef`, `CGColorRef`, `SecKeyRef`, `IOSurfaceRef`, ...),
    or a typedef so declared itself (`CFTypeRef`). ARC does not manage them:
    they never get `objc-arc`.
  - Objective-C objects in code without ARC (`*-nonARC.mm`), dispatch, XPC
    and os_object types among them where they are Objective-C objects
    (`OS_OBJECT_USE_OBJC`, the default in Objective-C); under ARC, `objc-arc`
    decides those (see [Objective-C](#objective-c)). As the C pointers they
    are in C++ (`struct dispatch_queue_s *`), the checkers do not check them,
    and neither does the family.

  Its guardians are the constructors of RetainPtr and OSObjectPtr,
  `retainPtr`, `adoptNS`, `adoptCF`, `adoptOSObject` and the like, and the
  `guardians` functions returning one of them.
- `objc-arc`: automatic reference counting keeps the Objective-C object (or
  block) alive (see [Objective-C](#objective-c)). A rule of the language, in
  force wherever the translation unit is compiled with `-fobjc-arc`.
- `gc-managed`: the pointer (or the object a reference designates) is, by
  its type, to an object of a `gc_managed_types` class of the extraction
  configuration, or of a class derived from one: a tracing garbage
  collector that scans the stack conservatively keeps it alive while the
  code has its address (see [The project's library](#the-projects-library)).
  Trusted, as the configuration is.
- `webkit-borrow`: what the pointer (or view) points to is borrowed through
  a live `WTF::Borrow`, whose object stops the program rather than
  reallocating or freeing its buffer (see [Invalidation](#invalidation)). A
  check at run time, not a checker: it counts whatever the configuration
  puts in force.
- `sanitizer`: a UBSan check that cannot recover (trapping, or not in
  `-fsanitize-recover`), enabled in the function (not disabled by
  `no_sanitize`, nor by the ignorelist for the main file, the function (its
  mangled name, the complete variant for constructors and destructors), the
  function's location or the operation's), with no
  `-fsanitize-skip-hot-cutoff`. Every operation of the function the check
  covers is taken to be trapped, whatever details of code generation may
  drop some checks. AddressSanitizer does not count.
- `trapv`: `-ftrapv` (not for division).
- `hardening`: the system library's implementation of the operation contains a
  check that stops the program. This includes libc++ hardening and bounded
  iterators.
- `configured`, `configured-trap`: the
  [extraction configuration](#the-projects-library) says the smart pointer
  is never null, or that its `operator->` traps on null.

Suppressing a warning (`#pragma clang unsafe_buffer_usage begin/end`,
`[[clang::suppress]]`) changes nothing: the obligation stays unsafe.

A *conditional* mechanism depends on a checker that runs in a separate build.
The summary records what the mechanism would decide, and the report applies it
only where the configuration says the checker is in force.

Analyses that depend on a warning (lifetime safety, for example) give credit
only where that warning is enabled (for lifetime safety, where Sema decides
to check the function). `-Wno-...`, `#pragma clang diagnostic ignored`, and
clang's suppression of warnings in system headers therefore never earn
credit.

### Lifetime safety

The score does not prove lifetimes itself: it asks clang's lifetime safety
analysis what it already computed. It is an estimate, meant to reward
enabling `-Wlifetime-safety`, fixing what it reports and adding the
annotations it needs. A dereference (or an access through a
[view](#views)) is credited `lifetime-safety` when:

- Sema runs the analysis on the function too, and
  `-Wlifetime-safety-use-after-scope` is enabled at the function, which is
  not larger than `-lifetime-safety-max-cfg-blocks` (Sema skips those). The
  score runs the analysis itself (see [Invalidation](#invalidation)),
  whatever the warnings; only this credit needs them;
- the function has no `try` or `__try`, indirect `goto`, `asm goto`, call to
  a `returns_twice` function such as `setjmp`, and is not a coroutine: the
  CFG does not model their control flow;
- the analysis reports no dangling or invalidated borrow anywhere in the
  function, but those it trusts `NODELETE` for: one report withdraws every
  lifetime credit of the function, whatever warnings are enabled; each use it
  reports is charged besides (see [Invalidation](#invalidation));
- the pointer, where the dereference evaluates it, holds at least one loan,
  and every loan it holds is of a local variable of the function (or part of
  one, or what it owns), a temporary, or a variable of static storage (or an
  element of a static array). What a static owner owns (`&gv[0]` of a global
  `std::vector`, `gs.c_str()`) is not: any call may change it;
- every value flowing into the pointer, directly or through other variables
  and expressions, holds a loan where it flows, or is a null pointer
  constant. A value the analysis does not model (what an unannotated call
  returns, a load through another pointer) holds none, so
  `int *p = c ? &x : unknown();` is not credited, nor is a pointer assigned
  such a value anywhere in the function, before or after the dereference.
  An uninitialized pointer has no value flowing into it: `int *p; if (c)
  p = &x; return *p;` is credited, as the analysis leaves reading an
  uninitialized variable to `-Wuninitialized`.

A call argument is credited the same way where the call evaluates it, which
decides the Lifetime obligations the callee exports for it, if the analysis
vouches for the callee too: the same conditions on the function hold there
(the analysis runs, its warning is enabled, and it reports nothing). For a
function in a header, every translation unit that defines it must vouch for
it. A credit through a chain of forwarding calls needs every function along
the chain vouched. `static-storage` and the WebKit rules decide whatever the
callee, as does a callee the link unit does not define. So enabling the
warning only in the callers' translation units, or only in some of those
defining a header function, credits nothing more, and defining a callee
costs no more than leaving it undefined.

The score does not look for what may end or change an object behind the
analysis' back (an alias it does not follow, a call given the object by
reference, a lambda capturing it, a union member written). This is accepted:
the estimate trends the right way.

`lifetimebound` is credited as the analysis uses it (see
[Lifetimebound](#lifetimebound)).

### Invalidation

A borrow dangles once what it borrows is out of scope (a local of an inner
scope, a temporary, a local returned or stored into a field or a global), or,
for a borrow into an owner (a pointer, reference, view or iterator into a
container's elements, what a `std::unique_ptr` owns), once the owner
reallocates, clears or resets what it owns, or is destroyed, even though the
owner itself is still alive. The lifetime safety analysis reports the use of
such a borrow: after the end of its scope or the return, or after a call it
models as invalidating (the mutating members of the standard containers,
`std::unique_ptr::reset`, assignment), an explicit destructor call,
`delete`, `free` or `std::destroy_at`. Each use it reports costs one more
`lifetime` obligation, at the use (for a borrow returned, at the return; for
one stored into a field or a global, at the borrow or the invalidation),
charged in the body (never exported), on top of the obligation of the
dereference itself, whose credit the report withdraws as any report does (see
[Lifetime safety](#lifetime-safety)). The analysis reports the first use of
each dangling or invalidated borrow, so this is one per reported use, not
one per use, and one per use however many borrows of it are reported
(`p = c ? &x : &y;` used out of scope costs one). What it only suspects is
not charged (nor credited): a borrow of something moved from (its warnings
say it "could be a false positive"), and a local of `main` stored into a
global (which dangles only after `main` returns). Each such obligation
records whether it is a use of a dangling borrow (out of scope, returned,
stored into a field or a global) or of an invalidated one (after an
invalidating call, a destructor call, `delete`); reports show them apart
under the `lifetime` outcome they have ("of which reported dangling N,
reported invalidated M"; JSON `reported` in the matrix cell), the trusted
`NODELETE` invalidations included.

- The score runs the analysis itself, with options of its own, and reports
  nothing: whatever the warnings enabled (`-Wlifetime-safety`, `-w`) and the
  analysis' flags (`-lifetime-safety-max-cfg-blocks`,
  `-fno-lifetime-safety-c`), the same is charged, so enabling the warnings
  never raises the score, and only the `lifetime-safety` credit needs them.
  It runs on a function with a body (not dependent, defaulted or implicit),
  in C++ or C, not Objective-C (which Sema does not analyze), in a
  translation unit without errors stopping compilation, where it may credit
  something, or report something: where the function has a temporary, uses
  a local variable or a parameter other than by loading or assigning its
  value (takes its address, binds a reference to it, calls a member of it,
  lets an array decay, captures it by reference), or contains a `delete`, a
  call of a mutating member of a standard container, a destructor,
  `std::destroy_at` or a function freeing memory; elsewhere nothing borrows
  what could end. It does not check the uses of destructors at the end of a
  scope, the escapes of fields, nor the annotations, which only some
  warnings enable. Under `-fexperimental-lifetime-safety-tu-analysis` it
  builds the CFG with the options of that mode.
- It does not run on a function whose CFG has more than 5,000 blocks, a cap
  on its cost on huge (often generated) functions, not an option: such a
  function is neither charged what it would report nor credited.
- One exception: `-flifetime-safety-inference` (cc1, experimental) adds
  implicit `lifetimebound` attributes to what the analysis run by Sema
  infers them for, before the score extracts, so enabling it with the
  warnings may raise the score.
- An invalidation by a call of a function declared WebKit's `NODELETE`
  (`[[clang::annotate("webkit.nodelete")]]`, on it or a method it
  overrides; for `std::destroy_at`, on the destructor it runs) is trusted,
  `unchecked-annotation`: the function promises to destroy nothing. Only if
  the translation unit has its body, for the NoDelete checker to check, and
  it frees no memory (`free`, `realloc` or `ownership_takes`), which it says
  it does. WebKit's NoDelete checker does not run when compiling, so the
  report lists each such function, at the declaration carrying the
  annotation, with its credit in "Trusted annotations" (kind `nodelete`,
  `not-checked`: "unchecked (no checker runs)" in text). A trusted
  invalidation does not withdraw the credit of the rest of the function, only
  of the use reported.

WebKit's `WTF::Borrow` (`wtf/Borrow.h`) keeps what it borrows from being
invalidated: while a Borrow of an object exists, the object stops the
program (`RELEASE_ASSERT`, always on) instead of reallocating or freeing its
buffer (a `Vector` growing). A dereference, an access through a view, or a
pointer or view passed to a call is credited `webkit-borrow` (trapped) when:

- the conditions on the function of [Lifetime safety](#lifetime-safety)
  hold, but that no warning need be enabled: a Borrow is checked at run
  time. A dangling or invalidated borrow reported in the function withdraws
  the credit, as it does `lifetime-safety`'s (what the Borrow keeps valid
  was freed, or the Borrow itself ended);
- the value holds at least one loan, and every loan it holds borrows a
  `WTF::Borrow<T>` of the function: a local variable
  (`Borrow v = obj->vector(); use(v->span());`) or a temporary
  (`use(borrow(obj->vector())->span())`, alive until the end of the full
  expression). Borrow's accessors are `lifetimebound`, so what they return
  (`get`, `->`, `operator T&`, `[]`, `begin`, `end`, `keys`, `values`), and
  what `lifetimebound` members of `T` return from it, borrow the Borrow.
  Every value flowing into the pointer must hold a loan, as for
  `lifetime-safety`;
- `T` implements the CanBorrow protocol: it, or one of its bases (private
  ones too, as `WTF::Vector`'s), derives from `WTF::CanBorrow` or declares
  `setIsBorrowed` and `crashIfBorrowed`.

The analysis reports a use once the Borrow ends. An argument so credited
decides the Lifetime obligations its callee exports for it, whatever the
callee (as `static-storage` does): the Borrow outlives the call. Indexing a
Borrow (`borrow(x)[0]`) or iterating over it (`for (auto &e : borrow(x))`)
accesses the elements of what it borrows, as indexing or iterating over the
container does, which costs nothing. The Borrow is recognized by name
(`WTF::Borrow`), whatever WebKit families the configuration puts in force:
it is a check at run time, not a checker. A `NonEscapableBorrow`
(`wtf/NonEscapableBorrow.h`) lends an object to Swift through a lease the
analysis does not see into, and is not credited.

### Objective-C

In the C++ functions of an Objective-C++ translation unit (Objective-C
methods are not scored), an Objective-C object pointer is a pointer:

- `p->ivar` dereferences it: a Null and a Lifetime obligation (but not through
  `self`, in a block).
- A message uses its receiver: a Lifetime obligation (messaging nil does
  nothing: no Null), but not for `self`, `super`, a class, or the object
  `alloc` returns. A property access is a message. The method it calls is
  not known (methods are not scored): as for a callee that is not known, what
  it may do with each argument is charged at the message (`kind: message` in
  the summary), so that wrapping a use in a message (`[o take:p]`) is charged
  as a call of `sink(p)` is. It is not an indirect call: it costs no
  `indirect_call.base`.
- Storing it where it outlives the function is an Escape, and a callee that
  is not known may dereference and store it (`object` in the summary), but
  not index it: arithmetic on an Objective-C object pointer is ill-formed, so
  it has no Bounds obligation. A value of a class whose only pointers are
  Objective-C object pointers is passed as an object too.
- A parameter exports what is done with it, as a C pointer's does, and a
  value of a class holding one holds a pointer.

Without ARC it is a raw pointer, which `webkit-retained` may decide. Under ARC
(`-fobjc-arc`), ARC retains every Objective-C object (and block) pointer the
code has, however it got it, copied it or returned it; what ARC does not
retain is charged where ARC gets it, once:

- a read of `__unsafe_unretained` storage (but `self`) is a Lifetime
  obligation (exported to the callers when it reads a parameter): what it
  reads may be gone;
- so is a `__bridge` or `__bridge_transfer` conversion of a C pointer (a
  `void *`, or a Core Foundation pointer, which `webkit-retained` may
  decide), about the C pointer.

`objc-arc` then discharges:

- the Lifetime obligations of dereferencing, messaging and passing (to any
  callee) an Objective-C object or block pointer. `__weak` storage gives a
  retained value or nil (never a dangling pointer), `__autoreleasing`
  storage (an out-parameter) an object alive until its autorelease pool
  drains: an out-parameter written inside an `@autoreleasepool` the caller
  outlives may dangle, which the score does not see;
- the Escape obligation of storing an Objective-C object pointer into
  storage of an Objective-C object pointer type that is not
  `__unsafe_unretained`, which retains it (or, `__weak`, becomes nil when the
  object is freed): the type of the variable or member stored into, or,
  where the store does not show it (an element of an aggregate or of a
  container, whose type ARC infers `__strong`), that of the value stored
  before it is converted to `void *` or an integer. An object converted to
  `void *` (`gv = (__bridge void *)o`) is a raw pointer stored. Each value
  of a store decides on its own (`gp = Pair{o, p}` is the escape of `p`); a
  value of a class holding only such pointers holds none.

The Null obligation of `p->ivar` stays: accessing an instance variable
through nil is a null dereference. A block ARC retains is alive during a call
(`objc-arc` decides the Lifetime of passing it), but storing it lets what it
captures escape, as before: ARC copies the block and retains the objects it
captures, not the C++ pointers.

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
  argument. When the analysis is unsure, it exports rather than charging once:
  charging every call costs at least as much as the body, which is charged
  instead (a fallback) when no call is known.

A function exports an obligation only for a parameter that can carry it: a
pointer of any kind (to an object, a function or a member, or a block), a
reference, a class or union, or an integer or enumeration at least as wide as
a pointer. Obligations that depend only on other parameters (`bool`, `int`,
`double`, `float`) stay in the body.

### Export kinds

One principle decides where a caller-only obligation is charged:

- What is **local** (not reached through a parameter, and not what the caller
  passes) is the function's: charged **once, in its body**.
- What the **caller passes** is the caller's to deal with: it is exported, and
  each call is charged it unless what the call knows about its argument
  decides it. The callee-checkable categories (Null and the others above) stay
  in the body whatever the operand is.

A value that may be either is split. In
`int f(const char *s, bool c) { const char *t = c ? s : heapStr(); return *t; }`
the Lifetime obligation of `*t` is charged once in `f` (for what `heapStr()`
returns), and `f` exports one for `s` too, as `*s` would: a caller passing a
literal, `nullptr` or a live local decides that part, but not the part of
`f`'s own. What may be a parameter's or local is such a value wherever it is:
chosen by `?:`, assigned in a loop (the analysis of variables is
flow-insensitive), constructed from both (`W(s, heapStr())`), or the address
of a local. A use of a variable that may change it (taking its address,
passing it by non-const reference, assigning or incrementing it in a lambda
capturing it by reference) leaves it computed some other way; reading it,
also in such a lambda, or discarding it (`(void)p`) does not. What a call given a parameter returns (`lookup(s)`, `s->get()`) is
taken to be reached through it, and neither a null pointer constant nor
static storage (a string literal, `"abc"_s`, which nothing ends) is a value
of the function's own: `c ? s : nullptr` is `s`'s alone.

| Kind | What it is |
|---|---|
| `argument` | What the caller passes is exactly the parameter's value: possibly copied, offset, or chosen by `?:`; a view parameter, or a copy of it (see [Views](#views)); or what a call returns for a `lifetimebound` parameter given exactly the parameter (see [Lifetimebound](#lifetimebound)). |
| `opaque` | What the caller passes is computed from the parameter in some other way, or from several parameters. |
| `into` | A store into `this` (fields, or what fields hold by value), from setters and member initializers. |

What a call can decide about each kind:

- `argument`: a Lifetime obligation is decided if the argument is credited
  (`lifetime-safety`, for a callee the analysis vouches for, see
  [Lifetime safety](#lifetime-safety); `static-storage`; `webkit-borrow`; or
  the WebKit rules where they are in force), or, for a view, if what it views is. Whether the
  callee ends what
  it is given before using it is not looked for: its own lifetime warnings
  are trusted to see that. An Escape obligation is decided if the argument
  points to static storage or is null. Nothing decides Bounds, Cast or Union
  at a call.
- `opaque`: only an argument through which nothing reached ends
  (`static-storage`: `nullptr`, `"abc"_s`) decides a Lifetime or Escape
  obligation. Otherwise the call is charged unless it forwards the parameter
  the obligation depends on. Values loaded through a parameter, values that
  depend on several parameters (a Lifetime or Escape obligation is exported
  for each of them that may pass a pointer, a Bounds, Cast or Union
  obligation for the lowest only), and lambda captures (exported for `this`,
  so always charged at the call) are opaque.
  So are an escape of a value holding pointers (a struct, or several values
  stored at once), and fields of parameters (see
  [Fields of by-value parameters](#fields-of-by-value-parameters)).
- `into`: `own-storage`, when the call's object is a local or a temporary.

Only a parameter that may pass a pointer (a pointer, a reference, a class
holding one; not a struct of integers) takes the part of a value that may
also be local: what may be a value of the function's own or computed from a
parameter holding no pointer is the function's alone, charged in its body.

When the argument of a call *forwards* a parameter of the caller, whatever the
call does not decide is exported by the caller in turn. An argument that may
also be a value of the caller's own (`g(c ? s : heapStr())`) is split as
above: the call is charged as if it forwarded nothing, once, for that part,
and the caller exports what the call does not decide for the parameter too. A copy forwards what
it copies: an argument constructed by placement `new`
(`new (p) T(std::forward<U>(v))`) forwards `v`; a temporary of class type
computed from a parameter (a copy of it, `JSValue::decode(param)`) bound to
a reference forwards it opaquely (and has the call charged too if it may be
a value of the caller's own, `W(param, heap())`, as any such argument does);
and the copies of
the bases and members an implicit copy (or move) constructor makes, which
are charged where it is called (it has no summary), are given parts of its
argument, so that `Request{request}` forwards the parameter `request`
opaquely to them: copying a parameter three times exports one obligation per
slot. They are one call, of one object given one argument, charged at most
one obligation of each category for each of the two however many members
hold pointers. An argument that names several parameters (`c ? taken : notTaken`, a
temporary `Pair(p, q)`, a closure capturing them) forwards each of them that
may pass a pointer (not a `Weight` of floats), as `opaque` exports: each
takes what the callee exports of the Lifetime and Escape categories, the
first also its Bounds, Cast and Union exports. A part of the argument that
cannot hold a pointer (a `bool`, a `float`, an integer narrower than a
pointer: `w.frequencyClass()`, a size) adds nothing, so `Edge(taken,
w.kind())` forwards `taken` alone; nor does an integer variable of the
function's own (an index, a size computed from a parameter:
`m_input.first(n)` is the object's, not the parameter's `n` was computed
from), while an integer parameter (an encoded value) does. One whose parameters are only reached
through a variable (an aggregate used with other parameters in an
expression, which the flow-insensitive analysis takes to depend on all of
them) forwards none of them: the call is charged.

A function exports **at most one obligation of each kind** (each category,
`argument`, `opaque` or `into`) for each parameter (`this`
included), what it forwards from its calls included. The kinds of a category are kept apart, as
a call decides them differently: `f(S *s) { return deref(s->p); }` exports
both the `argument` dereference of `s` and the `opaque` one of `s->p`, and
passing `&global` decides only the first. So
`int g(int *p) { return *p + *p; }` and
`int g(int *p) { return deref(p) + deref(p); }` both cost each call of `g` one
Lifetime obligation, as a callee-checkable obligation checked once in the
helper does. A call still pays what its callee exports for each of its
arguments: `g(&a); g(&b);` with locals costs two, while a function that calls
`g` twice with its own parameter exports one. Were every chain of forwarding
calls counted (as if every call were inlined), the counts would multiply along
the paths of the call graph and a few deep call chains would dominate the
score.

A call pays **at most one obligation of each category for each argument**:
the `argument` and `opaque` exports of a category are one requirement on what
it passes (that it, and what is reached through it, stays alive, or outlives
where it is stored), of which the `opaque` export asks more. The call is
charged one if any of them is not decided by its argument, and nothing if
all are: `f(&global)` above pays one (for `s->p`), `f(&local)` one, and
`f(nullptr)` none. Each is still decided on its own, as above, and the
caller forwarding its parameter exports each (an `argument` export it
forwards stays decidable by its own callers). The part of an argument that
may be the caller's own (`f(c ? s : heapS())`) pays so at the call too. A
fallback, which stands for the calls not known, pays likewise. An `into`
export is another obligation: it asks the object not to outlive what is
stored in it, which a local object decides, while the escape of the object
itself (`g = this`) asks it to outlive where it is stored, which static
storage decides; no argument decides both, and each is charged.

So is an argument holding several pointers charged once in each category:
dereferencing, storing or indexing several fields of a struct parameter (by
value, by reference or through a pointer), the elements a view gives, or
the fields of an aggregate temporary, exports one obligation of each slot
for the parameter; storing the object (or several objects made of it) is
one escape (see [Escapes](#escapes)); a callee that is not known is charged
once for the argument; and the members an implicit copy constructor copies
are one call. Each parameter is charged on its own: the elements of an
expanded parameter pack, and each parameter an argument names
(`c ? p : q`), are parameters of their own.

No call decides a Bounds, Cast or Union obligation, so for these the excess
stays in the body: of a function's own obligations of one of these
categories for a parameter, the first in source order is exported, and the
others are charged once in the function's body. A function that casts its
parameter a hundred times costs 99 in its body and one per call. What a
function forwards from its calls is still capped at one.

The elements of an expanded parameter pack (`validationFail(const Args &...
args)`) are parameters like any other: each is a value of its own, with its
own obligations, at every call.

For `this`, only Into obligations and the Cast obligation of a downcast of
`this` itself are exported: what type the object really has is up to the code
naming it, so `static_cast<Derived &>(*this)` (or `static_cast<Derived *>(this)`,
as in a CRTP base) is charged at each call. Whether the operand is `this`
itself is decided by where its value comes from, so a copy of `this`
(`Base *p = this;`), a reference bound to `*this` (`Base &self = *this;`)
and `&*this` count; a field (a pointer or a reference) does not. Other casts
and union reads that depend on `this` (`static_cast<T *>(m_ptr)`,
`reinterpret_cast<long *>(this)`, `static_cast<D *>(&m_base)`, reading a
union member of the object) are
charged once, in the member function's body: no caller can do anything about
them, and an accessor called from everywhere would otherwise cost one at each
of its calls. So is a helper's cast of a part of the object: passing `this`
to a helper (`helper(this)`) forwards its Cast exports to the callers of the
member function, but passing a part of the object (`helper(&m_x)`,
`helper(m_array)`, `m_x.self()`, or what a `lifetimebound` accessor of the
object returns, `helper(data())`, unless the class is a view, whose value is
what it views, or it returns a pointer to the object's class, `self()`)
charges them at that call, once; what the
helper stores in the part is still stored in the object (an `into` export).
A field the member function itself assigns from a parameter (or a
constructor initializes with one, or a lambda capturing `this` assigns) has
that parameter's value where the function reads it, so `m_p = p; return static_cast<T *>(m_p);` exports the
cast for `p`, as `static_cast<T *>(p)` does. A fresh allocation (a `new`
that is not given a pointer to construct in, or only fresh allocations
(`new (malloc(n)) T`), a replaceable global
`operator new`, a function of system code declared `__attribute__((malloc))`
or `alloc_size`, as clang declares `malloc`, `calloc`, `realloc` and
`aligned_alloc`, or `strdup`, the `allocate` of a standard class, or an
`allocators` entry of the extraction configuration, see
[The project's library](#the-projects-library)) is the function's own,
whatever size the callers ask for: `static_cast<T *>(malloc(n))` is charged
once in the body, not exported for `n`. The attributes of a function of the
project are not trusted (nothing checks that it allocates): its allocator
is named by `allocators`. A lambda is charged so for its captures, which are the fields
of its closure object: a cast or union read of the captured `this` or
`*this`, of what is reached through them, or of a captured variable is
charged once in the lambda's body, however many times it is called; one of a
parameter of the lambda is exported, as for any function. The lifetime of
`this` is charged where the call names the object (the dereference in
`p->f()`), also when the member function passes `this` (or `*this`) to a
function (`helper(this)`, a static member function, a free function): what
the helper exports for the lifetime of its argument itself is not charged
at that call, while what it exports for what the object holds is. A lambda
is not such a member function: its call operator's `this` is the closure,
and the captured `this` one of its captures, so `helper(this)` in a lambda
is charged the lifetime of its argument at the call, as any argument
computed from the captures is, while `this->x` in it is not charged (an
approximation: telling the captured `this` apart would need a fact of its
own in the summaries). The exception is a view of the scored code: its
const member functions export the Lifetime obligations of what they
dereference through the view's pointer fields, as `opaque` exports (see
[Views](#views)).

### Calls whose callers are not all known (fallbacks)

| Charge | When | Counted |
|---|---|---|
| `body-fallback` | Some calls of the function are not visible. | always |
| `api-fallback` | Code outside the link unit may call the function (`External` visibility). | only where `open_api` says the API is open |
| none (dead) | Nothing can call the function. | — |

A fallback charges, at the definition, everything that a call that knows
nothing would be charged. Fallbacks are charged *in addition to* the known
calls. Like the exports at calls, they are charged per definition, not per
instantiation: the specializations of a template (or of a lambda in one)
share the location of its definition, and are charged one fallback for
each parameter, with the per-slot maximum of what each would be charged.

- A function gets a `body-fallback` when its address is taken (it is named
  other than to call it), it is `main`, it overrides a method declared in
  system code, it is the call operator of an object passed to system code, it
  is a lambda that is not called immediately, or it is in a virtual family
  with a member pointer to it. The code of system functions is not looked
  into: what they call without being given it (a specialization of
  `std::hash`, a function found by argument-dependent lookup) is not seen,
  nor is what an implicit assignment or destructor calls. A function named
  as a template argument of a function or class template of the scored code
  (`call<setter>(p)` with `template <void (*F)(int *)> void call(int *p) {
  F(p); }`, generated bindings' `IDLAttribute<...>::set<setter>`) is not
  address-taken there: the specializations call it directly, which charges
  its exports to their callers, and only one that stores or passes on the
  parameter takes its address. As an argument of a system template, of an
  alias template or of a variable template (`v<f>`), it is address-taken; a
  concept-id (`C<f>`, `requires C<f>`) is not evaluated, and does not take
  it. A captureless lambda converted to a function pointer
  (`call<+[](int *p) { ... }>(q)`) is its call operator: calling or naming
  the pointer calls or names the call operator (for a generic lambda,
  `call<[](auto *p) { ... }>(q)`, the specialization the conversion uses).
- A function is dead when it is internal or discardable (an implicit
  instantiation, or an inline function of the main file, hidden or local to
  a function: an inline function of a header is `External`, as code outside
  the link unit may include the header), its address is not taken, and nothing reaches it from outside
  its call-graph SCC. No exported obligation is charged for it. Its body
  obligations still count.

### Virtual, indirect and unresolved calls

- **Virtual calls** are charged, for each parameter and each kind of export
  (each category, `argument` or `opaque`, ...), one obligation if any method
  of the override family exports one of that kind, each counted with what
  its own calls bring (its virtual calls included). This is as if the worst
  method for each kind were inlined; what
  the call's arguments decide is then decided as for any
  call. So a method that discharges most of what it exports cannot hide what
  another method exports (a cast, say), and a method that only delegates (to
  its own family, as a decorator does, or to another method) costs what it
  reaches, not nothing.
  - **Counted, not weighed.** The analysis counts obligations because the
    weights belong to the report.
  - **An estimate.** A call is charged no more than the worst method for each
    kind, even if no single method is that bad. A recursion through a
    family (a composite calling its children, methods calling each other
    through their families) is one inlined body, as a direct recursion is:
    the methods in the cycle are charged once each, with the worst of the
    other methods of each family.
  - **Allowlists.** An allowlist entry for the method the call names covers
    the charge.

  This assumes that the link unit has every overrider.
- **Indirect calls** go through a function pointer, a member-function pointer,
  a block, or `std::function`-like type erasure. Each costs the
  `indirect_call.base` weight. Each pointer-like argument is charged one
  Lifetime, one Bounds and one Escape obligation: a pointer (through a
  conversion to `void *` or to an integer, also an integer local initialized
  so: `long v = (long)p; f(v);`, though only the initializer is followed, not
  what is assigned later), or a value of a class holding
  pointers (a struct with pointer fields, a view, a closure, a block), which
  counts as one argument however many pointers it holds. A reference
  argument, the object of a call through a member pointer, is charged only
  the Escape obligation. A null pointer constant passes nothing. They are
  decided by what the call knows about the argument, as the exports of a
  known callee are (static storage, the lifetime analysis, WebKit rules), and
  an argument forwarding a parameter of the caller exports what it does not
  decide. A `noescape` in the callee's type decides the Escape obligation
  (`unchecked-annotation`) when the call names the variable, parameter or
  field holding the pointer (through `*` and `.*`); a call through another
  expression (a call result, an array element) gets no credit. A pointer
  offset from a parameter (`p + 1`) forwards it; an argument only computed
  from one (`s.p`, `*pp`) exports what the call does not decide as `opaque`
  exports of it. A pointer only to static storage (a string literal, a
  global) is charged neither its Lifetime nor its Escape obligation; its
  Bounds obligation stays (what it points to may still be overrun), as at
  the calls of a helper it is given to.
- **Unresolved calls** are direct calls of a non-system function that the link
  unit does not define, and virtual calls whose family has no definition.
  They are charged like indirect calls, without the base weight for direct
  calls (the object of a member function, and the one a constructor
  constructs, is charged its Escape obligation). A `noescape` on a parameter
  of the declaration the call names decides the Escape obligation of its
  argument. The translation unit records, with each call whose callee it
  does not define, what each argument passes (`"u": "pointer"`
  or `"reference"`). The whole-program step charges them only if
  no reachable function is defined in the link unit; otherwise the callee's
  exports apply, and its own `noescape` gives credit only if checked (see
  [Annotations](#annotations)).
  A `_Nonnull` or `returns_nonnull` result of such a callee (or of an indirect
  call whose function type declares it) is trusted, as any value declared
  non-null is (see [Nullability](#nullability)), and listed with the
  declaration trusted (the declaration holding the pointer called, or, for
  an indirect call through another expression such as `get_fn()()`, an
  "(indirect callee)" entry at the call). A call reaching a definition still
  lists it if the definition is not declared to return non-null where it is
  defined (so that its returns are not charged).
- A cast or union read inside an unknown callee belongs to the callee. It is
  not charged at the call.

### Escapes

A pointer, or an object holding pointers (a view, a struct, a closure, a
block), escapes when it is stored somewhere that outlives the call: a global
or thread-local variable, through a pointer or reference, the heap (`new`), an
exception, a coroutine frame, or a system function that keeps it. Each store
is one Escape obligation, however many pointers it stores (a struct holding
two, a braced list, a pointer to pointers). It is decided if all it stores
points only to static storage or is null, and is `fresh-allocation` if all
it stores is that or a fresh allocation (`g = new T`, `m_buffer =
static_cast<T *>(malloc(n))`): the heap memory the function allocated is
its own to give away (`configured` if an `allocators` function allocated
it, see [The project's library](#the-projects-library)). So is the value of a
local pointer variable (not a parameter, not static, not `__block`) whose
initializer and every assignment, anywhere in the function and the lambdas
in it, give it a fresh allocation or null, at least one a fresh allocation,
and that nothing else may change: every other use only reads it (or
captures it by reference in a lambda); its address is not taken, no
reference (not even a const one) binds it or the result of an assignment to
it, it is not incremented or offset in place (`T *newBuffer =
static_cast<T *>(malloc(n)); m_buffer = newBuffer;`). Whatever path reaches
the store, it then holds a fresh allocation, null, or (uninitialized) no
valid pointer at all. Reading it elsewhere (passing it by value, storing it
twice) does not disqualify it: each store is decided alike, so one
allocation stored twice is accepted as fresh at both stores (two owners),
an imprecision accepted for an estimate.
Escapes that depend on a parameter are exported. A null pointer constant and a value-initialization store
nothing; a braced list stores its elements; what a constant initializer
stores points only to static storage; what `new` allocates escapes with its
pointer only (what it holds escapes where it is initialized). An integer a
pointer is converted to (`(uintptr_t)p`) is stored as the pointer, while a
store computed from what is stored already (`g += n`, `g = g + n`) is not an
escape.

What an owner class owns does not escape where an object of it is stored:
the owner keeps it alive itself, sharing or taking over its ownership, so
the copy cannot dangle. The owners are the classes of `owner_types` and those
annotated `[[gsl::Owner]]` (see [Owner invariants](#owner-invariants)) outside
system code, and `std::unique_ptr` and `std::shared_ptr`. Their own pointer
fields do not count, nor what the type arguments of a class of the
configuration or of a smart pointer hold (`RefPtr<Node>`): a smart pointer's
type argument is what it points to. What they hold otherwise still counts:
another field or base that holds pointers, a `std::unique_ptr`'s deleter, and
the type arguments of an annotated class template, which may be a container's
elements (`Box<int *>`; the standard containers are system code, and keep
their rule). So a `WTF::String` or a `Ref<T>` stored into a global, appended
to a container (`new (NotNull, end()) T(value)` in `Vector::append`), or set
in a field (`m_str = str`), copied or moved, is no Escape obligation, nor is a
struct holding only such owners. A struct holding a raw pointer, a view or a
weak pointer (`WeakPtr`, `std::weak_ptr`) beside an owner still is one, and
so is the raw pointer a smart pointer adopts (`g = std::unique_ptr<T>(p)`,
`m_ptr = RefPtr<T>(p)`), and so is what a standard factory constructs the
object it returns from (`g = std::make_unique<T>(&x)`, as `new T(&x)` would
store). As for the owner invariant, the class is trusted unchecked, and
the report shows it: a store letting no pointer escape but what owner
classes own is one Escape obligation, discharged by `owner-invariant` and
naming the outermost owner class stored (the first, of an aggregate holding
several), whatever else the store holds; the report credits that class
with it (see [Owner invariants](#owner-invariants)). A standard smart
pointer, which no summary locates, is named by none: its stores are only
counted among the `owner-invariant` credits of the Escape category.

A store into the object a member function is called on (a field of `this`,
or what it holds by value, as a member initializer or a setter stores) is an
escape only if that object outlives the caller, which only the caller knows:
it is an `into` export, whatever is stored, decided at each call whose object
(or the object a constructor constructs) is a local or a temporary of the
caller (`own-storage`). So `RefPtr<T> q = p;` into a local costs nothing, while
initializing a global, or what `new` allocates, is charged what the
constructor stores. A store into the object of what is only reached through
the object itself (`m_buffer = inlineBuffer()`, `m_next = this`, `m_a =
m_b->c`) lets nothing new escape the object: `own-storage`, not exported. A
free function storing through a reference to a local
(`set(local, p)`) is charged as an escape: only member functions have `into`
exports. A temporary built by a user-provided constructor is the
caller's own (what the constructor stores into it is decided at the
construction); storing it, if its class holds pointers, stores what the
constructor was given, as for a braced list: `G = Holder(&local)`, `*out = Holder(&local)` and
`gv.push_back(Holder(&local))` cost one escape each.

What a member function stores in an object that is neither storage of the
caller's own nor its `this` (`m_types->add([&validate] { ... })`,
`globalMap().ensure(key, [&] { ... })`) is charged once at that call, as an
escape, whatever it may store: the call does not say which argument is
stored. A closure capturing by reference given, as a callable wrapper
(`std::function`, or a `callable_wrappers` class of the extraction
configuration, as `WTF::Function`), to a parameter of a function of the link unit that takes
it over (by value or by rvalue reference, not `noescape`) may be kept past
the call too: it is an escape of what it captures, as storing it would be
(`[&validate]` costs an escape of the parameter `validate` at each call).
The closure is followed through local variables: a lambda kept in one
(`auto l = [&v] { ... }; m.add(l)`) or a wrapper constructed from one and
moved (`Fn f = [&v] { ... }; m.add(std::move(f))`). A parameter that only
calls it takes it by const reference.

The system function models are deliberately coarse:

- a non-const member function (not a lookup such as `find` or `erase`) of a
  standard holder that may keep pointers: a smart pointer, `std::function`,
  `std::any`, or a container or `std::optional` one of whose type arguments
  holds pointers (`std::vector<int *>`, not `std::string`). The call is one
  escape, whatever it is given but owners (above): `gv.push_back(Rec{&x, &c})` and
  `gv.emplace_back(p, q)` into a global vector cost one each, and so does an
  lvalue the container may keep by reference (`emplace_back(x)` into a vector
  of `std::reference_wrapper`);
- `lifetime_capture_by` parameters;
- assignment operators of system types;
- `memcpy` and `memmove` into a destination that is not the function's own;
- smart pointer adoption and aliasing `std::shared_ptr`;
- `std::thread`, `std::async`, `dispatch_async` blocks, `pthread_create`, and
  `dispatch_async_f`-like contexts; a block given to a parameter not declared
  `noescape`.

An argument of class type passed by value to such a member function (an
iterator, an allocator) stores nothing but an initializer list. Each modeled
store is an escape where its target is not storage of the caller's own (an
`into` export where it is the object of a member function). A view and an
object holding references (`std::tuple<int *&>`, which stores through them
when assigned) are never storage of the caller's own, though rebinding a local
view stores nothing. The algorithms (`std::copy` into a global array),
`std::swap`, `std::exchange` and other C functions that keep pointers are not
modeled; a C++ callable given to a system function is assumed to be called
during the call.

Escapes are recognized syntactically: the escape facts of the lifetime safety
analysis exist only where Sema runs it, are about the loans of local storage
held at function exit rather than about what is stored where, and drop what
the analysis does not model.

Returning a pointer is not an escape. Returning a lambda (possibly converted
to `std::function`) that captures a local by reference (or binds an
init-capture by reference to one) is one escape. Only the returned expression
itself is looked at, and the initializer of a local variable it names
(`auto l = [&x] {...}; return l;`), not what is assigned to the variable nor
what a returned struct holds.

### Nullability

A pointer declared `_Nonnull` (or a `nonnull` parameter, or a
`returns_nonnull` function) moves the Null obligation of dereferencing it to
the places where values are converted to it: arguments, initializations,
assignments, returns and casts. Each conversion is a Null obligation of the
code that converts (also default arguments, default member initializers and
the elements of braced lists). `known-non-null` or a trapping nullability or
`nonnull` sanitizer can discharge it. Dereferencing a value whose type is
`_Nonnull` (a parameter, variable or field, a call result, a cast, a pointer
read through another pointer), a `nonnull` parameter, or the result of a
`returns_nonnull` function has no Null obligation. A parameter is trusted
only if every other declaration of its function in the translation unit
writes `_Nonnull` or `nonnull` on it too (a declaration in a header
annotates the definition; one added before the header does not), and every
method it overrides does; one only declared `nonnull` (whose assignments are
not conversions) is not trusted if the body uses it other than by reading
its value (assigning it, taking its address, binding a reference to it).

The rule is local, and an estimate: a declaration is trusted as the
translation unit sees it. What gives a `_Nonnull` pointer null without a
conversion is not charged: zero- or default-initialization, an alias that
does not declare the pointer `_Nonnull` (`int *_Nonnull *` converted to
`int **`), a call through a pointer to a function of another type, code
outside the link unit, or another translation unit that sees the
declaration without `_Nonnull`.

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
`-remap-file`) are scored. A function or class is system code if its
definition is, when the translation unit has it: a function that a system
header declares and the translation unit defines is project code. One that the translation unit does
not define gets the library model, even if the link unit defines it.
Code a system macro expands into the project's code is scored, but a cast
the macro's body spells, together with what it converts (but literals), is
system code (`CFSTR("abc")`): a cast of what the macro is given
(`SYS_CAST(p)`, even `SYS_CAST(f(p))`), a number it converts itself
(`SYS_CAST(0x1000)`), or one a macro of the project
spells around a system macro, is the project's.
Baselines do not compare roots: compare the `system roots` lines of the two
reports.

### The project's library

What the analysis knows of a library beyond the standard one comes from the
project: `--ssaf-unsafety-config=<file>` gives the extractor a YAML file
(nothing about a project's library is built in):

```yaml
version: 1
never_null_pointers: [ "WTF::Ref", "WTF::UniqueRef" ]
trapped_pointers: [ "WTF::CheckedPtr", "WTF::WeakPtr" ]
nullable_pointers: [ "WTF::RefPtr", "WTF::CheckedPtr" ]
guardians: [ "WTF::protect" ]
pointer_accessors: [ get, ptr ]   # the default is [ get ]
static_storage_wrappers: [ "WTF::StringLiterals::operator\"\"_s", "WTF::unsafeSpan" ]
allocators: [ "WTF::fastMalloc", "WTF::FastMalloc::malloc" ]
boundary_functions: [ "bmalloc::*", "pas_*", "WTF::fastFree" ]
extent_views: [ "WTF::StringView", "WTF::ASCIILiteral" ]
callable_wrappers: [ "WTF::Function", "WTF::CompletionHandler" ]
gc_managed_types: [ "JSC::JSCell" ]
static_storage_types: [ "WTF::ASCIILiteral" ]
owner_types: [ "WTF::RefPtr", "WTF::Ref", "WTF::String" ]
```

Names are qualified class (or class template) and function names, without
template arguments, spelled as clang prints them: `WTF::Ref`,
`Outer::Inner` for a nested class (of a class template too),
`(anonymous namespace)::Ptr` for a class of an anonymous namespace,
`Alloc::alloc` for a member of a class template. For the Null obligation of dereferencing what
such a smart pointer gives (`r->m`, `r.ptr()->m`):

- a `never_null_pointers` class gives non-null pointers from `operator->` and
  its accessors: `configured` (discharged);
- the `operator->` of a `trapped_pointers` class checks the pointer and stops
  the program: `configured-trap` (trapped);
- a null check of the pointer wins over both (`known-non-null`);
- the null checks of a `nullable_pointers` class (`if (p)`, `if (!p)`,
  `p.get()`, comparisons with `nullptr`) and its assignments are followed as
  those of a `std::shared_ptr` are (`known-non-null`), including one
  constructed from a never-null pointer (`RefPtr x = ref;`). That trust in
  the never-null class is credited `known-non-null`, and is not listed
  under it in the report's trusted annotations;
- a `guardians` function given a pointer (`protect(p)`) returns a smart
  pointer as null as `p`: `protect(p)->m` is non-null where `p` is, and
  makes `p` known to be non-null after it. Where a WebKit family is in force,
  its argument is decided for the Lifetime obligations as a guardian
  constructor's is, for the family of the smart pointer it returns (see
  `webkit-ref-counted`).

For `static-storage`, the result of a `static_storage_wrappers` function
(a literal operator, a function, or a member function, as clang prints its
qualified name: an inline namespace is kept where the name would be ambiguous
without it) only points into what its first argument (the object, for a
member function; the string literal, for a literal operator) points into:
given static storage, it is static storage. What such a function (or an
immediate, `consteval`, one) converts is its own doing, whatever it is
given: its casts are not exported, nor is what its calls do with its
parameters forwarded; both are charged once in it (`"abc"_span8` viewing the
characters as bytes).

A `static_storage_types` class only holds pointers to static storage
(`WTF::ASCIILiteral`, whose constructors only take literals): what is
obtained from an object of it is `static-storage`, wherever the object is
(a local variable, a parameter, a temporary, a `static constexpr` one): a
field read of it, what a member function, operator or conversion called
on it returns if it is a pointer or a view (`lit.characters()`,
`lit.span()`, `(const char *)lit`; not an integer, nor another object it
makes, as the RetainPtr of `createCFString()`), or the object itself as a
value (`f(lit)`, `g = lit`).
The class itself is matched, not one derived from it. What is stored into
such an object is charged as any store, and so is what a member function
of the class is given. Nothing checks that the class keeps its promise: a
factory that takes any pointer (`ASCIILiteral::fromLiteralUnsafe`) is
trusted as the entry is.

An `owner_types` class is an owner class, as one annotated
`[[gsl::Owner]]` is (see [Owner invariants](#owner-invariants)): it is
trusted to keep alive what its pointer fields point to. The class itself
is matched (any specialization of a listed template), not one derived from
it. Unlike an annotated class, it is not trusted to keep them non-null (a
`RefPtr` or a `String` may hold null): the Null obligations of its own
fields stay in its member functions. Storing an object of it lets nothing
it owns escape, what its type arguments hold included (see
[Escapes](#escapes)): list a container only if its elements hold no
pointer that may dangle. WebKit's `SWIFT_SELF_CONTAINED` now means Swift's `Escapable` (a
`WeakPtr` is too), which says nothing of ownership: its owners are listed
here.

A `gc_managed_types` class has its objects kept alive by a tracing garbage
collector that scans the stack (and registers) conservatively (JSC's
`JSC::JSCell`): an object of it, or of a class derived from it (as far as
the translation unit defines the class), is alive while the code has its
address. The type of the pointer decides (that of the object a reference
designates), however the code got it: the result of a cast is (the cast is
charged on its own), a `void *` or an integer encoding a pointer is not.
Only a pointer to such an object is: not one into it (`&cell->m_x`, an
element of a vector it holds, its out-of-line storage), whose type is
another. Every object of the class is taken to be allocated by the
collector (not a local variable, nor an element of a container).
`gc-managed` discharges:

- the Lifetime obligation of dereferencing such a pointer (`cell->m`,
  `*cell`), in the body: it is not exported, so a parameter of such a type
  exports no Lifetime obligation, and neither does a pointer loaded through
  another one (`p->m_cell->m`);
- the Lifetime obligation of passing one to a call (or the object a
  reference designates; a reference to such a pointer too), whatever the
  parameter's type (`const void *`), including to a callee that is not
  known (an indirect or unresolved call);
- the Lifetime obligation of a use of one the lifetime safety analysis
  reports dangling or invalidated (after the scope of a handle it was got
  from, say), when a variable of its own holds the pointer or it is
  computed: not one loaded from storage the borrow may be of (a reference
  to a vector's element, `*pp`); the report still withdraws the
  `lifetime-safety` credit of the function's other pointers.

Storing such a pointer is still an escape: storage the collector does not
trace (the `malloc` heap, a global) does not keep the object alive. Its
Null, Cast and other obligations are unchanged.

An `allocators` function returns a fresh allocation, as `malloc` does (the
allocation attributes of a function of the project are not trusted): a cast
of what it returns is charged where it is written, and storing it is
`configured`, naming the allocator (see [Export kinds](#export-kinds) and
[Escapes](#escapes)).

A `boundary_functions` pattern (an `llvm::GlobPattern` on the qualified
name: `*` matches any characters, `::` included, and `?`, `[`, `]`, `{`,
`}` are metacharacters, unlike in the report's patterns) names functions that are a boundary, as
system code is, but still scored: the project's allocator, whose internals
(casting addresses, walking its own pages) no caller can do anything about.
What a boundary function exports is charged once at its definition (a
`body-fallback`, if anything calls it), with what its own calls bring, and
not at its calls, which charge and forward nothing: `Vector::append`
reaching `fastFree` is not charged libpas' casts. A virtual call is charged
the overrides that are not boundaries only. Reports list the boundary
functions apart: how many the patterns match and what is charged in them,
then each charged something (`bmalloc::api::free at ... ('bmalloc::*'): N
points`), and warn about a pattern that is `*` or matches more than a
tenth of the functions charged or matched.

The entries are trusted unchecked: what they say of a class is the
configuration's responsibility. A `configured` or `configured-trap`
obligation names the class (or allocator) it trusts, so that reports list
each never-null, trapped and allocator entry among the trusted annotations
with the obligations it decides (`never_null WTF::Ref at ...: unchecked
(extraction configuration), N points`, `allocator WTF::fastMalloc at ...`);
an entry that decides nothing (misspelled, or never dereferenced) is not
listed. What the other entries decide is shown by the mechanism they enable
(`known-non-null`, `webkit-ref-counted`, `webkit-checked`,
`static-storage`, `gc-managed`, which only `gc_managed_types` enables; an
`allocators` entry also keeps casts in the body,
which the report does not count), and is not told apart from what the
mechanism decides by itself: a `static_storage_wrappers`,
`static_storage_types` or `guardians`
entry naming a function (or class) that does not keep its promise lowers the score
without the report naming the entry. Review those entries as code. Each translation unit records the fingerprint of the
file (16 hexadecimal digits of its SHA-256): reports show the
configurations, warn when the translation units of a link unit used
different ones (or some none), and a baseline extracted with another tells
so ("the extraction configuration changed").

### Annotations

- **Checked annotations.** `noescape` on a parameter of a definition in the
  link unit is trusted if and only if `-Wlifetime-safety-noescape` is enabled
  at the declaration and silent for it. The warning only sees the parameter
  escape through a return, into a field, a global or `this`; the score takes
  it as it is. Across copies, being trusted in any translation unit is
  enough (the copies are the same code). When trusted, the escapes of the
  parameter's own value are charged in the body (and at calls that forward
  it) instead of at its callers; what it points to, and what is computed
  from it (`opaque` exports), stays exported. An annotation is only recorded
  for a parameter some Escape obligation depends on, or that some call
  forwards. Other annotations are listed as untrusted,
  with why (`fired`: the warning reported it; `disabled`: the warning was
  off), and their escapes stay exported. When the analysis does not run on
  the function (no CFG, or a CFG larger than
  `-lifetime-safety-max-cfg-blocks`), nothing checked the annotation: it is
  listed as untrusted, `not analyzed`. Annotations
  are listed where their function is defined, with the parameter's index
  (from 0) and name.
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
    what it points to), unless static storage already decides it.
  - `_Nonnull` or `returns_nonnull` on the result: the result is trusted, as
    any declaration of a value non-null (see [Nullability](#nullability));
    each call relying on it is listed as one Null obligation it discharges
    (kind `nonnull`), what dereferencing the result would cost otherwise. A
    call through an expression that names no holder (`get_fn()()`) is listed
    as an "(indirect callee)" at the call. The listing is kept even where the
    link unit defines the function, if the definition is not declared to
    return non-null where it is defined (its returns are then not charged).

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
- **`lifetimebound`.** Trusted unchecked, as described in
  [Lifetimebound](#lifetimebound).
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
clang infers for the standard library) into the call's result, so the result
holds the loans of those arguments. Then:

- A dereference of the result (`*pickp(&x)`, `*v.data()`, `s.c_str()[0]`),
  or of a variable holding it (`int *q = pickp(&x); *q`), is credited
  `lifetime-safety` when those loans are of local storage (see
  [Lifetime safety](#lifetime-safety)), as any other pointer holding local
  loans: the callee's annotations are trusted as the analysis trusts them,
  whether or not they are checked. The analysis warns when the storage has
  ended (`r = pickp(&x)` in a scope that ends before `*r`), or a container
  invalidates what it returned, and then the function gets no credit.
- A call that returns such an argument, which is exactly a parameter of the
  caller, is an `argument` export of that parameter. So a cast helper
  `template <class T> T *as(void *p [[clang::lifetimebound]])` costs what the
  inline `static_cast<T *>(p)` costs: `as<Foo>(a)->x` is decided at the call
  of the caller by what it passes for `a`. Without the annotation, the export
  is `opaque` and charged at that call. Annotating such helpers gives the
  credit.

The annotations are trusted unchecked, wherever the callee is: no warning
checks that a result borrows only from the annotated parameters. The report
lists each `lifetimebound` annotation of a definition in the link unit as
`unchecked`. The credit of an `argument` export that the callers decide is
reported where it is decided (`lifetime-safety` at the call), not with the
annotation.

This credit is trusted and invisible: a `lifetimebound` helper that lies (it
returns something other than what it borrows from the annotated parameter,
e.g. a pointer to a global or to the heap) launders the credit of its callers,
and the report shows only that the annotation exists, not what it credits.
This is accepted: the annotation is cheap to audit where it is listed, and
the score is an estimate.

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

- `lifetime-safety`: what the view views (the loans the analysis gives it)
  where the access uses it is local storage (see
  [Lifetime safety](#lifetime-safety)). For a range-based `for`, that is
  where the loop reads the view.
  That includes a view a call returns for `lifetimebound` arguments, as a
  `std::string_view` converted from a `std::string` (libc++'s conversion is
  `lifetimebound`), or what `begin()` returns.
- exported: a view parameter (passed by value) that is only copied or given
  to const member functions is the parameter's, as a pointer parameter is: an
  `argument` export. So is a library view constructed from a pointer
  parameter (`std::span<int> s(p, n)`). A call decides it by what it passes:
  `lifetime-safety` for a view of a live local array or container,
  `static-storage` for a view of a string literal or a global array
  (`at(G, 1)`, `first("abc")`).

A parameter that is a view knowing its extent (a `std::span` or
`std::basic_string_view`, by value or by reference, or an `extent_views`
class of the extraction configuration, as `WTF::StringView`) lets the
function keep what it indexes through it in bounds, so that is the
function's own doing: its Bounds obligations are not exported for the view
(charged in the body), nor are those a callee exports for a pointer computed
from it (`load(b.data())`, charged once at the function's definition,
however many calls bring them). In `equal(const T *a, std::span<const T> b)`
only the indexing of `a` is the callers'. Other views (any other
`[[gsl::Pointer]]` class, the iterators of the standard containers) do not
tell their extent: their Bounds obligations are exported as a pointer's.

A view of the scored code (a class of the project annotated
`[[gsl::Pointer]]`) is scored in its member functions. In a const member
function, a dereference of a pointer field the class declares (`p[i]` in
`int &operator[](size_t i) const { return p[i]; }`), or an access through a
view field, is about what the view views where the function is called: its
Lifetime obligation is an `opaque` export for the object, charged at each
call. A non-const member function may change the view first: its
dereferences are charged once, in its body.

What is not charged, or not credited:

- `std::ranges` views (`std::views::take`, `std::ranges::subrange`...) and
  `std::mdspan` are not `[[gsl::Pointer]]`: accessing through them is not
  charged.
- A view parameter assigned to, even from itself (`s = s.subspan(1);
  s[0]`), makes its exports opaque.
- A view passed by `const` reference (`const std::span<int> &`) is charged
  at the callers even for a live local: only views passed by value are
  decided at calls.

### Fields of by-value parameters

A pointer field read from a parameter passed by value
(`int unbox(Box b) { return *b.p; }`) is what the caller passed, but what a
call knows about a struct is not looked into: the Lifetime obligation is an
`opaque` export, charged at each call (`unbox(Box{&x})` costs one, where
`unbox(int *)` with `unbox(&x)` costs nothing).

### Owner invariants

A class annotated `[[gsl::Owner]]` or `swift_attr("import_owned")` (the
former `SWIFT_SELF_CONTAINED`; on the class itself, or on the template it
instantiates; an explicit or partial specialization only if annotated
itself; API notes may add the attribute), or listed in `owner_types` of the
extraction configuration (see [The project's library](#the-projects-library)),
is trusted to keep its own pointer fields valid. In its non-static member functions, the Null and Lifetime
obligations of `this->p` (`*p`, `p->m`, `p->*m`, `p->f()`) are discharged
(for an `owner_types` class, only the Lifetime ones, here and below).
The Null obligation of dereferencing the class's own `std::unique_ptr` or
`std::shared_ptr` field `m` (`*m`, `m->f()`, `m.operator*()`, and `m[i]` of a
smart pointer to an array) is discharged too, and so are the Null and Lifetime
obligations of `m.get()->f()` and `*m.get()`. A smart pointer's dereference has
no Lifetime obligation, and the Bounds obligation of `m[i]` stays. Library
hardening that traps a null smart pointer is preferred, and so is a null check.
A `std::unique_ptr` whose deleter names a fancy `pointer` type is not credited.
The following are excluded:

- constructors, destructors, coroutines, lambdas and blocks;
- derived classes (also through a using-declaration), and the Null
  obligations of fields of other objects (the Lifetime obligations of both
  are discharged as below);
- `p[i]` and `*(p + 1)` of raw pointer fields, elements of arrays of smart
  pointers (`a[0]->f()`), fields of anonymous struct or union members, and
  fields reached through a copy of `this`;
- classes in system code, and classes no summary locates (each class
  credited is listed by name and place);
- Cast and Union obligations.

What a member function does to the fields (`p = nullptr`, `m.reset()`,
`std::move(m)`) is part of what the class is trusted for, as is what it does
between calls; the report lists the trusted class. This includes using a
field the same function has just nulled or freed: `p = nullptr; return *p;`
and `delete p; return *p;` are discharged by `owner-invariant`. The analysis
does not look for them, to stay simple.

A non-null value assigned in the same function, such as
`m = std::make_unique<T>()`, `m.reset(new T)` or `p = new T`, is proven by
`known-non-null` instead, until something might change the field again.

The class keeps what any of its objects points to alive as long as the
object is, not only `this`. A pointer read out of an object of the class
is one of:

- a pointer field of it (`o.m_ptr`, `p->m_ptr`);
- what an accessor of the class whose object is `lifetimebound` returns: a
  pointer (`s.impl()`, `r.get()`, `r->m`, `operator T *`), a view, or, for
  a reference parameter, an object (`*r`, `operator T &`);
- what a function only returning its argument returns, given one of these
  (`unwrap(o.m_ptr)`, a function whose body is `return p;`).

Where the object is alive, the Lifetime obligation of dereferencing such a
pointer (`o.m_ptr->x`, `*s.impl()`), of accessing an element through such
a view, and that a callee exports for it as an argument (`f(o.m_ptr)`,
`hash(key.impl())`, `useRef(*r)`) are discharged by `owner-invariant`,
naming the class; they are not exported. So a copy constructor
`RefPtr(const RefPtr &o) : m_ptr(refIfNotNull(o.m_ptr))` exports nothing
for `o`, and copying a `RefPtr` costs its callers nothing. The credit of a
view accessor (`s.span8()[i]` of a `String`) trusts that the object owns
the buffer the view points to, so a constructor that makes it not
(`String::createWithoutCopying`, viewing the caller's buffer) is trusted
where the object is constructed. The object is alive when it is:

- a parameter (by value, or a reference, which designates an object alive
  during the call), a local variable (not a reference, nor captured by a
  lambda), a temporary (alive until the end of the full expression);
- what a pointer other than `this` points to (`p->m_ptr`, `(*p).m_ptr`):
  the dereference of the pointer has its own Lifetime obligation, which
  stays (charged once, for the object);
- `this` in a member function (of any class, `p.get()->x` for a field
  `RefPtr<T> p`): its caller pays for the object, as for a reference
  parameter (not in a constructor, a destructor, or a lambda capturing
  `this`, which may be called once the object is gone);
- a field of an object alive (`h.p.get()`, `this->m_impl.get()` in a member
  function).

A reference that may be dangling, which nothing charges, is not: one a call
returns (`global().get()`), a local reference, a capture by reference. Nor
is a global or static object, which any call may change. Neither is code a
block or a coroutine runs, which may run once the object is gone, nor a
pointer kept in a variable (`T *p = r.get(); ...; p->x`): what changes the
owner in between may free it. The lifetime safety analysis reports a use
of such a pointer after the owner is destroyed (or, for the standard
containers, changed), which is charged (see [Invalidation](#invalidation)).
The Null obligation of such a dereference is not discharged: a `RefPtr`
may be null. As for `this`, the class is trusted for what is done to the
object behind its back, which is not looked for: a call given the pointer
and the object (`f(r.get(), r)`) may make the object let go of what the
pointer points to, and `delete r.get(); r->x` is discharged. Nor is the
object itself looked at once it is alive: a member function that may free
`*this` (`deref(); return m_impl.get()->x;`, `delete this`), or a call that frees
what a reference parameter designates, before the field is read, is
discharged.

The report lists every owner class with its credit, that of call arguments
included. A Null obligation that a
null check discharges (`known-non-null`, as in `p ? *p : 0` or `if (m) m->f()`)
does not credit the class; for a raw pointer field, the class still discharges
the Lifetime obligation.

### Deduplication

A body obligation is keyed by (file, line, column, macro expansion chain,
ordinal, category). If several translation units or instantiations have the
same key, the obligation is counted once with its worst verdict. Calls and
fallbacks are deduplicated in the same way. A function local to its
translation unit (with internal linkage, or no linkage, as a lambda) defined
in a header is one entity per translation unit including it; the copies are
one function, whose fallback is charged once. A fallback is keyed by the
definition: the copies and specializations defined there are charged one
fallback for each parameter, the per-slot maximum of theirs, attributed to
all of them. Linking merges summaries, so the result does not depend on link
order.

## Invariances

The score is designed to stay constant under the transformations below. The
notes after the table give the exceptions.

| Transformation | Invariant? |
|---|---|
| Reformatting, renaming, reordering declarations | Yes |
| Splitting or joining expressions, introducing locals (`int *q = p;`) | Yes, in general (a fresh allocation is told by the expression stored, or by a local only ever given fresh allocations or null: `g = new int` and `int *p = new int; g = p;` are both one, while `int *p = c ? new int : q; g = p;` is an unsafe escape) |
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
  (`known-non-null`, `known-nonzero`, `lifetime-safety`) may differ if the
  split changes the control flow, for example by moving code into a loop.
- **Moving code between translation units.** Unresolved-call charges depend
  only on whether the link unit defines the callee. All translation units must
  use the same flags; otherwise the worst verdict wins, and the report warns
  about differing system roots.
- **Translation units including a header.** Copies are deduplicated by key,
  and inline and internal functions in headers, and the lambdas in them, are
  charged once. A
  translation unit that checks a `noescape`
  annotation when the others do not makes it trusted (decrease, by design: the
  copies are the same code).
- **Template instantiations.** Body obligations are keyed by the pattern's
  location, with the worst verdict across instantiations. Exports are charged
  per call site, not per instantiation, and fallbacks once per definition
  (the template, or a lambda in it), with the per-slot maximum across
  instantiations. Implicit instantiations are
  discardable and have no API fallback. With an open API, each *explicit*
  instantiation definition is an external function with an API fallback,
  charged once for the template, with the per-slot maximum across them.
- **Macros.** Each expansion counts, as each hand-written copy would. A macro
  used inside a template counts once per expansion site, not per
  instantiation. In a macro defined in a system header, warning-gated analyses
  give no credit.
- **Callee-checkable categories.** `deref(p) + deref(q)` costs 1 Null, while
  `*p + *q` costs 2. The check belongs in the helper.
- **Link order.** Merging is order-independent, and the lit tests diff both
  orders.

### Exceptions to outlining invariance

Exports follow chains of forwarding calls. The known exceptions for
caller-only categories are:

- **One per kind.** A function exports at most one obligation of each kind
  for a parameter (see [Export kinds](#export-kinds)), so outlining `*p + *p`
  into a helper costs one Lifetime obligation per call instead of two, as for
  callee-checkable categories. Code that dereferences a parameter many times
  costs less behind a helper than inline. This is an under-charge, by design:
  otherwise counts multiply along call paths. For Bounds, Cast and Union,
  which no call decides, the helper's own obligations beyond the first are
  charged in its body, so outlining `p[i] + p[j]` costs the same as inline
  for one call (one in the body, one at the call); only what is forwarded
  through further calls is capped.
- **One per category at a call.** A call pays one of the `argument` and
  `opaque` exports of a category for an argument (see
  [Export kinds](#export-kinds)), so `f(s)` for `f(S *s) { return *s->p +
  s->x; }` costs one Lifetime obligation, while the same dereferences of a
  heap object inline cost two. An under-charge, by design: they are one
  requirement on what the call passes, and what fixes one (passing static
  storage, or holding the object alive) mostly fixes both.
- The lifetime of `this` is charged where the call names the object, not for
  each dereference through `this`, nor at each call passing `this` to a
  helper.
- A cast or union read in a member function about its own object (a cast of
  a field, a read of a union member of `*this`) is charged once in the member
  function, not at each call: an accessor that casts `m_ptr` called from ten
  places costs one Cast, while the cast written at the ten places costs ten.
  This is an under-charge, by design: no caller can discharge it, and charging
  it at every call made a few accessors dominate the score. A downcast of
  `this` itself is still charged at each call. A member function passing
  `this` to a free function (`helper(this)`) forwards the helper's Cast
  exports to its own callers, as for any parameter: these are charged at
  each call of the member function, while the helper's casts written inline
  in it would be charged once. One passing a part of the object
  (`helper(&m_val)`, an address within `this`) is charged the helper's casts
  at that call, once, as if they were written inline. The same holds for
  lambdas and their captures: the captured `this`, `*this` and variables are
  fields of the closure object, charged once in the lambda's body.
- The internals of a container (a cast of its buffer, `static_cast<T
  *>(malloc(n))`, storing a fresh allocation or its inline buffer in itself)
  are charged once, where they are written, not at each call that makes the
  container grow. A parameter stored in a field and cast in the same member
  function stays the callers'; one stored by a setter and cast by another
  member function of an object the caller owns (`Box b; b.set(p);
  b.get<T>()`) is charged once in the getter: an under-charge, bounded by the
  number of such getters.
- A downcast of `this` is told by its cast kind: `static_cast<D *>(this)`
  is charged at each call, `reinterpret_cast<D *>(this)` (or through `void
  *`) once in the body.
- A function storing what it is given through a member function of another
  object (`void escapeViaSetter(int *q) { G.set(q); }` for a global `G`)
  exports nothing: `Holder::set` exports an escape into its object, which
  is charged once at the call in `escapeViaSetter`, not at each call of it.
- A field of class type assigned with `operator=` (`m_box = b;`) is not
  seen as given `b`, as a pointer field is (`m_p = p;`): what depends on it
  is charged in the body.
- A pointer split into narrower integers and reassembled is taken to be
  computed from nothing the caller provides.
- Wrapping a pointer in a struct and casting it in a member function
  (`Box{p}.as<T>()`) costs one Cast per member function instead of one per
  call, as a field cast does; so does capturing it in a lambda. The
  under-charge is bounded by the number of such functions, and the lifetime
  of what a struct field points to is laundered the same way already (a
  pointer field of a by-value parameter is an opaque export, and one of
  `this` is not exported at all).
- A Lifetime or Escape obligation of a value that may be either of two
  parameters of a helper (`*(c ? a : b)` in `h(a, b)`) is exported for
  each, so that a call forwarding either moves it to its caller; a call
  forwarding neither (`h(&x, &y)`) is charged both, one more than the inline
  form. This is an over-charge, of one per parameter at most.
- Recursion: functions calling each other are one inlined body. Each
  parameter in a cycle of forwarding calls exports what the whole cycle
  exports (at most one obligation of each kind), and a call in the cycle
  that forwards a parameter charges nothing for it; what the cycle forwards
  computed from a parameter (`sum(p->next)`) is an Opaque export of it. A
  parameter in the cycle exports what another one does even if it only takes
  part of it, a small over-charge.
- An uncalled internal helper is dead and exports nothing. An external helper
  with no caller in the link unit is charged only through its API fallback,
  which a closed API does not count.
- A fallback is charged once per definition: a template (or a lambda in one)
  whose address is taken in N specializations costs its worst specialization
  for each kind once, while N hand-written functions would cost N fallbacks.
  This is an under-charge, by design, as for exports at calls: the cost of a
  template does not depend on how often the link unit instantiates it. The
  calls of each specialization are still charged.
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
  the helper (`lifetimebound`, trusted unchecked) removes the difference.
- A pointer field of a by-value parameter is an opaque export, charged at
  each call (`unbox(Box{&x})`), while a dereference of the field of a local
  struct written inline (`Box b{&x}; *b.p`) may be credited: the outlined
  form costs more. So does an accessor of a view of the project
  (`View::operator[]`), charged at each call whatever the view views.
- What a helper does to an object it is given (ending it, `p->~T()`) is not
  looked for: the helper's Lifetime exports are decided at its calls by what
  the caller passes, trusting the helper's own lifetime warnings, while the
  inline form may be reported by the analysis. This is an under-charge.
- Blocks are not functions of their own. Their obligations are charged to the
  enclosing contributor, without flow-sensitive credits, and they export
  nothing. Lambdas are functions of their own and follow the rules above.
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
  functions outside the link unit. Each pointer-like argument costs Lifetime,
  Bounds and Escape.
- Taking the address of a function, passing it or a functor to system code,
  or letting a lambda escape. Each adds a body fallback that charges the
  function's exports at its definition, on top of the known calls.
- Losing a credit: a disabled warning (`-Wno-lifetime-safety`), removing a
  sanitizer or hardening, a file added to a WebKit expectations file, or a
  `noescape` annotation whose warning fires or is disabled.
- New uses of dangling or invalidated borrows the lifetime safety analysis
  reports, whatever warnings are enabled (see [Invalidation](#invalidation)).
- Configuration changes: an opened API, higher weights, or removed allowlist
  entries or exclusions.

## Legitimate reductions

| Change | Why it is real |
|---|---|
| Local checks (`if (!p) return;` on locals, fields, globals or smart pointers, `if (b != 0)` on a local divisor, bounds checks before indexing) | `known-non-null`, `known-nonzero` or `constant-index` proves the obligation. |
| `_Nonnull` with conversions that are proven or checked | The Null obligation moves to conversions. They are free only where they are proven non-null, or where a trapping nullability sanitizer checks them. |
| References instead of nullable pointers | A body is charged neither a dereference nor indexing of a reference parameter. The risk moves to where the reference is formed (`*p` at the caller) and where it escapes. |
| `std::unique_ptr` / `std::shared_ptr` instead of raw owning pointers | A dereference is a Null precondition with no Lifetime obligation. It is trapped where the library's implementation checks it. |
| Typed APIs instead of `void *` (templates, typed callbacks, `dynamic_cast`, `std::variant`) | They remove Cast and Union obligations. These are never discharged at calls, so typing the code is the only way to remove them without an allowlist entry. |
| Hardening, bounded iterators, trapping UBSan, `-ftrapv` | Undefined behavior becomes a crash (trapped). |
| Safe Buffers adoption (`std::span`, hardened containers instead of pointer arithmetic) | Raw Bounds obligations become hardened preconditions (trapped). The Lifetime obligations stay: an access through a view has one, as a dereference has. The opt-out pragma does not help: the operations stay unsafe. |
| `-Wlifetime-safety` enabled and its warnings fixed, and checked `noescape` | Pointers holding only local loans are discharged in functions the analysis is silent on. Checked `noescape` keeps escapes in the body instead of at every caller. |
| `lifetimebound` on helpers that return what they are given | What they return holds what it borrows, and the helper costs what the inline code does. |
| WebKit SaferCpp rules (`RefPtr`/`Ref` guardians, `CheckedPtr`) with the checkers running | Lifetime is discharged (ref-counted) or trapped (checked), where the family is in force. |
| Adopting `WTF::Borrow` (`Borrow v = obj->vector(); use(v->span());`, `use(borrow(x)->span())`) for objects implementing CanBorrow | `webkit-borrow`: the object crashes rather than reallocating or freeing what is borrowed, so the Lifetime obligations are trapped, also at calls, in functions the analysis reports nothing in. |
| Owner annotations on classes that really own their pointer fields | `owner-invariant`. Trusted, so reviewers should audit the listed classes. |
| Deleting dead code | Its body obligations disappear. Its exports were not charged anyway. |
| Static storage for long-lived data | Lifetime and Escape of the outer level are discharged. |

## Reductions to audit

Each of these changes is visible in the report, and in a delta against a
baseline, which lists the configuration sections that changed (see
[Reading the report](UnsafetyScore.md#reading-the-report)).

| Change | Where it shows |
|---|---|
| Allowlist entries added or widened | The Allowlist section, the changed section `allowlist`, the allowlist credit, and its change per entry (also when a trusted wrapper or method covers more code) |
| `exclude` patterns | The Excluded section, "excluded penalty", the changed section `exclude` |
| `open_api` closed or narrowed | `not-counted` cells, `exported API:` in the header, the changed section `open_api` |
| `conditional` families added, or excluded files or expectations removed | `conditional mechanisms in force`, counterfactuals, the changed section `conditional` |
| Weights lowered | The changed section `weights` |
| Owner annotations added | "Owner invariants (trusted)", "Trusted annotations" |
| `noescape` annotations | "Trusted annotations" or "Untrusted annotations (credit withdrawn)" |
| `lifetimebound` annotations | "Trusted annotations" as `unchecked` |
| `noescape` on declarations outside the link unit (undefined functions, function pointer types), and the non-null results they declare (`_Nonnull`, `returns_nonnull`) | "Trusted annotations" as `unchecked (outside the link unit)` (undefined functions) or `unchecked (callee unknown)` (pointer types) with their credit (kind `noescape` or `nonnull`); the `unchecked_annotation` credit in JSON |
| `NODELETE` on functions that invalidate a borrow | "Trusted annotations" as `unchecked (no checker runs)` with their credit (kind `nodelete`); the `unchecked_annotation` credit in JSON |
| `WTF::Borrow` of classes implementing CanBorrow | `trapped:webkit-borrow` in the category breakdown |
| `webkit-retained` in force (RetainPtr protectors, `retainPtr(p)`, `adoptNS`, the files the Unretained checkers' expectations list) | `discharged:webkit-retained` in the category breakdown, its counterfactual, the changed section `conditional`; like the other families, the argument of a guardian is decided whatever it is |
| Compiling with ARC (`-fobjc-arc`) | `discharged:objc-arc` in the category breakdown; each read of `__unsafe_unretained` storage and `__bridge` of a C pointer stays unsafe |
| System roots | The `system roots` line, warnings |
| The extraction configuration (`--ssaf-unsafety-config`): `never_null_pointers`, `trapped_pointers`, `nullable_pointers`, `guardians`, `static_storage_wrappers`, `allocators`, `extent_views`, `callable_wrappers` | `extraction configuration <fingerprint>` in the header, a warning if translation units differ, `extraction_config_changed` in a delta; what its entries decide as `configured` or `configured-trap` in "Trusted annotations" and the `unchecked_annotation` credit |
| `gc_managed_types` of the extraction configuration | `discharged:gc-managed` in the lifetime breakdown (JSON: the `gc-managed` mechanism in `matrix`, `"lt": "gc-managed"` in summaries); not listed per entry |
| `static_storage_types` of the extraction configuration | More `discharged:static-storage` (escape, lifetime); not listed per entry |
| `boundary_functions` of the extraction configuration | The "Boundary functions" section (what is charged in them), a warning when a pattern matches more than a tenth of the functions |
| `-fwrapv` | `-fwrapv: signed overflow is defined in N of M translation units` in the header |
| `-fno-strict-aliasing` | `-fno-strict-aliasing: the aliasing rules are dropped in N of M translation units` in the header; fewer Cast obligations (see [Same representation](#same-representation)) |
| Analysis version | "the analysis changed (version N)", a warning |

Notes:

- **Allowlist.** The section lists the entities each entry matches and the
  credit for each entry. An entry for a function covers its calls entirely,
  including what it forwards to other functions, so allowlisting a wrapper
  also trusts what it wraps. A function's Bounds, Cast and Union exports
  are also covered at the calls of the helpers forwarding a parameter to it
  (and at their fallbacks), when every function the export comes from is
  covered: the charges record those roots. Prefer a narrow name and a
  `file`.
- **Conditional families.** The credit assumes that the WebKit checkers run
  and stay silent on those files.
- **Owner annotations** (`[[gsl::Owner]]`, `SWIFT_SELF_CONTAINED`) appear in
  "Trusted annotations" as `owner ... unchecked`. They are code, not
  configuration: the delta lists no section for them. Adding one trusts
  everything the class's member functions do with its own fields, including
  obvious misuse such as dereferencing a field just nulled or freed
  (`p = nullptr; return *p;`, see [Owner invariants](#owner-invariants)); the
  class is listed in the report.
- **Annotations outside the link unit** are trusted without any check: anyone
  can declare an external function or a function pointer type `noescape`.
  Each is listed per declaration, with what it discharges. They are code,
  not configuration: the delta lists no section for them. Defining
  the function in the link unit replaces the trust by the checked annotation
  of its definition.
- **`NODELETE`** is trusted without a check (WebKit's NoDelete checker does
  not run when compiling) where the translation unit has the function's
  body and it frees no memory: declaring a mutating member of a container
  `NODELETE` withdraws the charge of every use invalidated by it. Each such
  function is listed, at the declaration carrying the annotation, with what
  it discharges.
- **`WTF::Borrow`** is credited for any class implementing CanBorrow: the
  credit assumes that the class's mutators call `crashIfBorrowed`. A
  `WTF::Vector` is trapped against reallocation and freeing of its buffer
  (it checks when it allocates, reallocates, deallocates or swaps it), not
  against destroying elements (`shrink`, `removeLast`): a pointer to an
  element so destroyed is still credited.
- **System roots** (`--ssaf-unsafety-system-root=`, a different `-isysroot` or
  resource directory). The report shows one line per distinct set of roots,
  and warns about differing sets. Compare the `system roots` lines of two
  reports to see a change (moving the SDK or the checkout shows too). A
  given root that points into the project trusts project code.
- **Suppressions** (`#pragma clang unsafe_buffer_usage`, `[[clang::suppress]]`)
  do not reduce the score. Disabling a warning only withdraws credit.

## Known limitations

### Over-charges

- Callee-checkable obligations are charged in the body even if every caller
  passes valid values.
- Flow-insensitive parameter tracking: anything other than copies, offsets,
  `?:`, `std::move`/`std::forward` and `lifetimebound` results makes an
  export opaque; so do fields of by-value parameters.
- One lifetime warning in a function withdraws every lifetime credit of it.
- A lambda stored in a variable is assumed to escape, which adds a body
  fallback.
- What a lambda exports for its captures (not its casts and union reads of
  them, which are charged in its body) is charged at its calls, and also
  as a body fallback, as a lambda is address-taken (its call operator is
  reached through the closure object): once for the lambda, however many
  specializations of an enclosing template and translation units have it.
  The same code outlined into a named function is charged only at its
  calls.
- A sanitizer that checks dereferences of a `_Nonnull` parameter in the callee
  does not discharge the conversion at the call.
- Out-parameters (`*out = q` into the caller's local) are charged as escapes.
- No lifetime flow credits inside blocks.
- In a translation unit with errors, Sema does not run its analyses. Their
  credits (lifetime safety, `noescape` checks) are withheld.
- A byte copy from a derived object into its base, or from `const T *` into
  `T *`, counts as a copy between different types.
- An access through a pointer to a view (`p->front()`) is never credited,
  and an accessor of a view of the project is charged at each call. A view
  parameter assigned to, or given to a non-const member function, makes its
  exports opaque.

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
  and what values its constructors build. A system function the link unit defines is still
  modeled as the library. The views of the standard library are trusted to view
  exactly what they are constructed from, and their const member functions
  to change nothing and end nothing.
- **Boundary functions** of the extraction configuration are trusted to be
  what no caller can do anything about: their callers are not charged what
  they do with what they are given, which is charged once in their bodies.
  A pattern matching code that is not the project's allocator hides those
  charges at every call (the report lists the boundaries and what is
  charged in them).
- **Fresh allocations**: the allocation attributes of system code
  (`__attribute__((malloc))`, `alloc_size`) and the `allocators` of the
  extraction configuration are trusted to return memory the function owns,
  unchecked: a cast of what they return is charged in the body, and storing
  it is no escape (`fresh-allocation`, `configured`), also through a local
  only given fresh allocations or null (see [Escapes](#escapes)). A `new`
  given anything but a pointer to construct in (an arena by reference: `new
  (arena) T`) is taken to allocate, whatever its `operator new` does.
- **Views**: a const member function of a view of the project is trusted not
  to change the view unless the class has a mutable field.
- **Lifetime safety** is trusted (see [Lifetime safety](#lifetime-safety)):
  an alias it does not follow, or an operation ending or changing an object
  it does not see (a call given a local container by reference, a lambda
  capturing it) is credited; a helper the analysis vouches for has its
  Lifetime exports decided at its calls whatever it does to what it is given
  that the analysis does not see (an explicit destructor call); and
  `lifetimebound` is trusted whether or not it is right. A `noescape` is
  trusted when its warning is silent, even if the parameter escapes in a way
  the warning does not see (stored through a pointer, into a container).
- **Invalidation** is charged only where the analysis sees it: the members
  of the standard containers it models, not those of the project's
  containers (`WTF::Vector::append`), nor a container given by reference to
  a call or mutated by a lambda. `NODELETE` is trusted.
- **Objective-C**: methods are not scored and export nothing (a message is
  charged as a call of a function that is not known, whatever the method
  does), values read through Objective-C method parameters are not trusted
  non-null, Objective-C object pointer casts are not Cast obligations, and an
  Objective-C++ translation unit never checks `noescape`, nor gets the
  lifetime safety credit. ARC is trusted for what it retains (see
  [Objective-C](#objective-c)), also an element of a braced list
  initializing an `__unsafe_unretained` member and an `__autoreleasing`
  out-parameter; what a callee that is not known may store of a retained
  object is still charged as an escape at the call. `webkit-retained` does
  not learn the Core Foundation typedefs declared inside a class or a
  function, which the checkers do (the frameworks declare none there).
- **Nullability** is trusted as each translation unit declares it (see
  [Nullability](#nullability)): what gives a `_Nonnull` pointer null without
  a conversion the translation unit sees is not charged.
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
- **Dead code is not charged**: what a condition that folds to a constant
  skips (`if (verbose)` with `static const bool verbose = false;`, `if (0)`,
  the `else` of a constant true condition, `?:`, `while (0)` and
  `for (; false;)` bodies, the right operand of `false && x`), as the
  discarded branch of `if constexpr` and unevaluated operands (`sizeof`,
  `decltype`) are not. So is what follows, in the same block, a statement
  that always jumps away: `break`, `continue`, `return`, `goto`, `throw`, a
  call of a `noreturn` function (`abort()`, `__builtin_unreachable()`), a
  block ending in one, a label or `case` of one (`case 1: return;`), or an
  `if` whose constant condition takes such a branch (libpas'
  `do { if (!PAS_ENABLE_ASSERT) break; ... } while (0)`). Neither are its
  calls, so a helper only called from it exports nothing. The condition is
  folded in each translation unit and
  specialization as it is compiled there (a configuration macro, `sizeof(T)`
  in a specialization), not in a template's pattern. Code that only a debug
  configuration enables is therefore charged only in that configuration.
  Skipped code containing a label or a `case` of an enclosing `switch` is
  charged, as a jump may reach it (as CodeGen emits it).
- **Trusted without a check**: owner classes, annotations of code outside the
  link unit (`noescape` of undefined functions and of function and block
  pointer types), every `lifetimebound`,
  `_Nonnull`, `nonnull` and `returns_nonnull` declarations, WebKit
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
  not in the list: the standard algorithms `std::copy`, `std::copy_n` and
  `std::ranges::copy` are not byte copies (see [Byte copies](#byte-copies)),
  even from or into a `char` or `std::byte` range over an object.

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
- Under `-fno-strict-aliasing`, a pointer conversion between types of
  [the same representation](#same-representation) costs nothing: the score
  trusts that the compiler honors the flag.

The remaining routes are visible to reviewers:

- allowlisting the cast helper (the Allowlist section shows the credit and
  the functions it matches);
- excluding the files;
- closing the API (Cast exports of external functions that are not called
  inside the link unit are counted only with an open API);
- adding a system root that covers project code;
- making the cast helper a boundary function of the extraction
  configuration (`boundary_functions`): its casts are charged once, in its
  body, not at each call (the "Boundary functions" section lists it).

One route is **not** visible today: copying bytes into a destination whose
type was erased before the call (see
[Byte copies that are not charged](#byte-copies-that-are-not-charged)).
