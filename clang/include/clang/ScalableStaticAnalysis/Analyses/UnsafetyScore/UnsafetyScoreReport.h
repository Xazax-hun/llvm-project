//===- UnsafetyScoreReport.h ------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The report step of the unsafety score: it applies the configuration of a
// project (UnsafetyScoreConfig) to the UnsafetyScoreResult of a link unit and
// computes the penalty and how it breaks down (UnsafetyScoreReport).
//
// The configuration is a reviewed YAML file checked into the project:
//
//   version: 1
//   root: ../..                    # optional; relative to the file
//   weights:                       # millipoints; 1000 by default
//     default: 1000
//     categories: { bounds: 1500, cast: 500 }
//     indirect_call: { base: 100 }   # per call; its arguments are obligations
//   components:                    # the longest literal prefix wins
//     - { name: WebCore, paths: [ "Source/WebCore/**" ] }
//     - { name: WebCore/dom, paths: [ "Source/WebCore/dom/**" ] }
//   conditional:                   # conditional mechanisms in force
//     - family: webkit-ref-counted
//       excluded_files: [ "Source/WebCore/page/Legacy*.cpp" ]
//       expectations:              # files listing one path per line
//         - file: Source/WebCore/SaferCPPExpectations/UncountedExpectations
//           prefix: Source/WebCore/  # what the paths it lists are under
//           optional: false  # true: it may list only other link units' files
//   open_api:                      # whether api-fallback charges count
//     all: false
//     paths: [ "Source/WebKit/UIProcess/API/**" ]
//     functions: [ "WebKit::WKPage*" ]
//   exclude: [ "Source/ThirdParty/**" ]
//   allowlist:
//     - name: WTF::RefPtr
//       discharges: [ null, lifetime ]
//       justification: The smart pointer checks for null and keeps the
//         object alive.
//       owner: webkit-security@
//     - name: "WebCore::(anonymous namespace)::clampTo"
//       file: Source/WebCore/platform/graphics/Color.cpp
//       discharges: [ overflow ]
//       justification: Clamps.
//       owner: graphics@
//
// Every key is checked: an unknown or repeated key, a missing `version`,
// `justification` or `owner`, an unknown category or family, a repeated
// component, family or allowlist entry is an error.
//
// Patterns (ScorePattern): `*` matches any characters but the separator (`/`
// in paths, `:` in names, so `WTF::*` matches `WTF::RefPtr` but not
// `WTF::RefPtr::get`), `**` any characters, `?` one character but the
// separator, `\` escapes; nothing else is special. Paths are matched against
// the path of a file relative to the root, or its absolute path if it is not
// under the root (the report warns how many files are not). Files the
// configuration reads (expectations files, whose lines are paths, `#`
// starting a comment) are relative to the root, or to the directory of the
// configuration if it has none. The report warns about the lines of
// expectations files, `excluded_files` and `exclude` patterns that match no
// file of the link unit, and fails if no line of an expectations file does
// (its prefix is probably wrong), unless it is `optional` (a configuration
// shared by link units lists the expectations files of all). A file belongs
// to the component whose matching pattern has the longest literal prefix
// (the first one declared on a tie, with a warning).
//
// The configuration is fingerprinted (SHA-256 of the file and of the
// expectations files it reads), so that a report says which configuration it
// applies, the same in every checkout, and each section is recorded in a
// canonical text (the root as written, not as resolved on the machine, and
// the allowlist without justifications and owners), so that a delta lists
// the sections that changed. A report also records the version of the
// analysis (UnsafetyScoreAnalysisVersion): a delta against a baseline of
// another version warns that the change is the analysis' as well as the
// code's. A delta compares the totals, the penalty of each category and
// component, the credit of each allowlist entry, and the penalty of each
// file and function either report ranks (one missing from a list `--top` cut
// off is left out); it does not try to tell what explains the change.
//
// A report also lists the system roots the translation units trusted
// (UnsafetyScoreResult::SystemRoots), with their kinds and how many
// translation units trusted each set: it warns if they are not the same in
// every translation unit (code one trusts, another scores). It notes how many
// translation units define signed overflow (-fwrapv), whose wrapping
// arithmetic has no Overflow obligation, and how many drop the aliasing rules
// (-fno-strict-aliasing), whose pointer casts between integer types of the
// same representation have no Cast obligation, if any do.
//
// How a charge is scored, for each part of it (one category, one verdict):
//  1. Charges in an excluded file go to the excluded section, not the score.
//  2. api-fallback charges count only if the exported API is open (`open_api`
//     says so for their file or function); otherwise they are "not counted".
//  3. The verdict: that of the mechanism that decides it whatever the
//     configuration, otherwise the most favorable of the conditional
//     mechanisms in force for the file of the charge (a family is in force
//     where it is configured and the file is neither one of its excluded
//     files nor listed by one of its expectations files).
//  4. An unsafe part is "allowlisted" by the first entry that
//     lists its category and matches
//      - every owner of the charge (its code is in trusted functions; for a
//        fallback, the functions defined where it is charged), or
//      - for a call, its callee (the function the call names), and for a
//        fallback of a function without a definition, that function:
//        all of it, what the callee forwards its parameters to included.
//        Trusting a wrapper trusts what it passes on; or
//      - for a Bounds, Cast or Union export, each of its roots (the
//        functions whose own obligation it is, ChargedObligation::Roots),
//        each by some entry; the first of those in the configuration is
//        credited.
//  5. An unsafe part costs the weight of its category per
//     obligation; discharged, trapped, allowlisted and not counted parts cost
//     nothing (their weight is reported as credit). An indirect call costs
//     its `base` weight; what its callee may do with its arguments is
//     charged as Lifetime, Bounds and Escape obligations.
//
// What costs can also be laid out by line, file and function, where it is
// charged: the heat map (UnsafetyScoreHeatMap.h).
//
// Unsafe functions: the report counts the functions the link unit scores
// (ChargedEntity::Defined: defined in its scored code, not system code) whose
// definition is in a file that is not excluded, those of one name counted
// once, as Top functions ranks them: the specializations of a template, the
// copies of a function local to its translation unit in a header, and the
// overloads of a name are one function (a name with internal linkage is
// told apart by its file). A function is unsafe in a category if a part of
// that category that costs (step 5: unsafe, not discharged, trapped,
// allowlisted or not counted) is charged in a file that is not excluded to
// a charge it owns (ChargedObligation::Owners: in its body, at its calls,
// its fallbacks); unsafe if it is unsafe in some category or owns an
// indirect call that costs ("indirect-call"); fully safe otherwise. A
// function belongs to the component of the file of its definition (of the
// components of its copies' files, the first by name). The report gives how
// many are scored, unsafe, unsafe in each category, in total and per
// component, and a delta the change of their shares. Results of analysis
// versions before 22 do not list the functions defined: the report then
// counts none.
//
// Owner invariants: what owner classes discharge (Mechanism::
// OwnerInvariant) is trusted as an annotation is, so the report lists, for
// each class (by name and where it is defined, the specializations of a
// template together), how many obligations outside excluded files it
// discharges and what they would cost: reviewers audit the classes that
// claim to own their pointers as they audit the allowlist. The credit is
// keyed by the class (ChargedObligation::Trusts), so a configuration may
// later withdraw it per class, e.g. for those whose annotation no
// validating warning checks.
//
// Annotations: the annotations of the definitions of the link unit
// (UnsafetyScoreResult::Annotations) are listed where their function is
// defined, trusted or untrusted and why: a `noescape` is "checked" if its
// warning is enabled and silent in some translation unit defining the
// function; otherwise "fired" (the warning reported it) or "disabled" (the
// warning was disabled at the declaration). What an untrusted one would have
// discharged is charged. The owner classes are listed among the trusted
// ones, as "unchecked": no warning validates them. So are the annotations of
// code outside the link unit (Mechanism::UncheckedAnnotation), as
// "outside-link-unit" ("unchecked (outside the link unit)" in text) for a
// function the call names, or "callee-unknown" ("unchecked (callee
// unknown)") for what holds the pointer to a function or block called (see
// ChargedEntity::TrustedAt): for each declaration trusted and kind
// ("noescape" of a function the call names, "nonnull"), how many obligations
// outside excluded files it discharges and what they would cost ("nonnull":
// one per call whose result it declares non-null). The
// `lifetimebound` annotations of a function the link unit defines are listed
// as "unchecked": they are trusted wherever the function is. What the entries
// of the extraction configuration decide (Mechanism::Configured,
// ConfiguredTrap) is listed as "configured" ("unchecked (extraction
// configuration)" in text), and its boundary functions
// (AnnotationKind::Boundary) in their own section, with what is charged in
// them.
//
// Allowlist entries match the readable names of entities, decoded from their
// USRs (getReadableNameFromUSR): qualified names
// without template arguments or parameters, so an entry covers every
// specialization and overload of what it names. A name matches an entity
// whose name, or one of its enclosing scopes, matches it: `WTF::RefPtr`
// covers every member of every specialization of `RefPtr`, and the lambdas
// in them. Its leading scope must be literal (`*::get` is rejected). An
// entity with internal linkage (Internal) only matches an entry whose `file`
// matches the file it is declared in, since other files may have other
// entities of the same name; `file` restricts any entry to the entities of
// matching files. The report gives for each entry the entities and files it
// matches, and some of their names. USRs are not used: they are exact, but
// not something reviewers can read; an entry cannot single out one overload.
//
// TODO(FU-3): a small flat penalty per line of code for the undefined
// behavior the obligations do not model would be a weight here, applied per
// component; the result does not carry line counts yet.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREREPORT_H
#define LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREREPORT_H

#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScoreAnalysis.h"
#include "clang/ScalableStaticAnalysis/Core/Model/EntityIdTable.h"
#include "clang/ScalableStaticAnalysis/Core/Model/EntityName.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/raw_ostream.h"
#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace clang::ssaf {

struct UnsafetyScoreHeatMap;

constexpr unsigned NumObligationCategories =
    static_cast<unsigned>(ObligationCategory::Escape) + 1;

/// The version of what the analysis charges (the extraction and the
/// whole-program step), to bump whenever it changes for the same code.
/// Version 2: only caller-only obligations are exported (Null obligations
/// are charged once in the body), the Union category, and the exports about
/// `this`. Reports before it record none.
/// Version 3: nullability annotations move Null obligations to the
/// conversions to pointers declared non-null (provided every translation
/// unit sees the declarations so; API fallbacks charge the parameters an
/// external function relies on), and the pointer nullability model of the
/// dataflow framework discharges Null obligations.
/// Version 4: owner classes (`[[gsl::Owner]]`, `SWIFT_SELF_CONTAINED`)
/// discharge the Null and Lifetime obligations of dereferencing their own
/// pointer fields in their member functions (Mechanism::OwnerInvariant).
/// Version 5: indirect calls charge Lifetime, Bounds and Escape obligations
/// per level of indirection of their arguments (instead of unprotected
/// levels the report weighed), and so do calls of functions the link unit
/// does not define that are not system functions (and virtual calls none of
/// whose overriders it defines), as body obligations of the caller (or
/// exports, through its parameters); the Escape category charges storing a
/// pointer where it outlives the function. No configuration trusts such
/// callees: an allowlist entry for the calling function credits them as any
/// of its obligations.
/// Version 6: system code is code under the system roots of the translation
/// unit (the sysroot, the compiler's headers, its toolchain's libc++, the C
/// system include directories of the driver, and
/// `--ssaf-unsafety-system-root=`), not what clang calls a system header:
/// `#pragma clang system_header`, `-isystem` and line markers no longer
/// exempt code from the score, and code under a root is system code however
/// it is included; a function a system header declares is the project's if
/// the link unit defines it. Each translation unit records its roots;
/// reports show them, warn if the translation units used several sets, and
/// attribute a change of the roots to the environment.
/// Version 7: an annotation is only trusted where the warning validating it
/// checked it in every translation unit defining the function (enabled at
/// the declaration, its analysis ran, nothing reported): `noescape` on a
/// parameter of a definition (-Wlifetime-safety-noescape) keeps its escapes
/// in the body only then, and is otherwise exported to the calls; reports
/// list trusted and untrusted annotations. `noescape` in the type of an
/// indirect callee, or of a callee the link unit does not define, is not
/// trusted at all, and the non-null result of such a callee is a Null
/// obligation of its call.
/// Version 8: system functions that hide an unchecked cast are charged it at
/// their calls (`std::bit_cast`, `std::start_lifetime_as`, the
/// `shared_ptr` casts but `dynamic_pointer_cast`), and so are byte copies
/// (`memcpy` and the like, standard algorithms copying into bytes) of
/// another type, and byte sets to a nonzero value, into an object that may
/// have a trap representation (now also a dynamic class; an enumeration only
/// in C++ and without a fixed type); see Casts in the library in
/// UnsafetyScoreModel.md.
/// Version 9: the score is the same as in version 8; only the summaries
/// changed: obligations are written as runs (the levels of indirection of an
/// argument of an unresolved or indirect call as one entry), the ordinals of
/// unresolved calls relative to their base, keys with their default values
/// omitted, and the nullability views of a translation unit once, in its
/// marker, rather than with each contributor seeing them. Summaries of
/// earlier versions are rejected.
/// Version 10: the score is the same as in version 9; only the summaries
/// changed: each file is an entity named by the hash of its path, whose
/// summary has the path, and the other summaries refer to it by entity id;
/// the argument of a call for the implicit object is its key "this", a
/// parameter that is the implicit object is "this", and an argument's
/// parameter is omitted when it is its position. Summaries of earlier
/// versions are rejected.
/// Version 11: annotations of code outside the link unit are trusted
/// unchecked and listed by reports: `noescape` on a parameter of a callee
/// the link unit does not define (or of the method a virtual call none of
/// whose overriders it defines names), or in the type of a pointer to a
/// function or block a call names the holder of, discharges the Escape
/// obligation of the outer level of the argument, and the non-null result
/// of such a callee is no Null obligation of the call any more
/// (Mechanism::UncheckedAnnotation).
/// Version 12: `lifetimebound` is credited: the lifetime safety analysis
/// takes the result of a call to borrow only from its arguments for
/// `lifetimebound` parameters (or its object), so a dereference of it (or of
/// a local copy) is proven when they are, relying on the annotations of the
/// callee (Mechanism::LifetimeBound), and a call returning such an argument
/// that is exactly a parameter is an Argument export of it. Trusted if
/// checked (-Wlifetime-safety-lifetimebound-violation and
/// -Wlifetime-safety-suggestions enabled and silent) where the link unit
/// defines the callee, unchecked otherwise, and listed by reports. A pointer
/// field of a parameter of class type passed by value is the parameter's
/// (an Argument export), which a braced list, or a local variable
/// initialized by one, whose pointers are proven decides at a call.
/// Version 13: null checks of fields (`this->m`, `p->a`, `r.a`), of global,
/// static and aliased variables, and of standard smart pointers
/// (`std::unique_ptr`, `std::shared_ptr`) discharge the Null obligations of
/// the dereferences they protect (Mechanism::KnownNonNull), if nothing that
/// may change the pointer (a call, an overlapping store) comes between.
/// Version 14: a virtual call that may not reach its caller again is
/// charged what the worst method of the override family exports (by count
/// of obligations), not the sum of what every method exports, and records
/// that method (ChargedObligation::Override), if it stays the worst whatever
/// the callers of the caller and the conditional mechanisms decide; an
/// allowlist covers such a call only if it covers every method.
/// Version 15 was not used.
/// Version 16: owner classes also discharge the Null obligation of
/// dereferencing their own `std::unique_ptr` and `std::shared_ptr` fields
/// (`*m`, `m->f()`, `m[i]`) in their member functions
/// (Mechanism::OwnerInvariant).
/// Version 17: accessing an element through a view (a class annotated
/// `[[gsl::Pointer]]`: `std::span`, `std::string_view`, the iterators of the
/// containers) has the Lifetime obligation a dereference of a pointer has:
/// charged at the access for the views of the library (`s[i]`, `*it`,
/// `sv.front()`, once for a range-based for over a view), and exported for
/// the object by the const member functions of a view of the scored code. A
/// view is proven, exported, and decided at calls (by-value arguments,
/// objects of such accessors) as a pointer is.
/// Version 18: the model is simplified into an estimate (the score is not
/// comparable with version 17): other analyses are trusted as they are;
/// the Suppressed verdict is gone; nullability is local (no cross-TU views
/// or flow model); lifetime safety is credited by one query on its loans;
/// calls of unknown callees charge one set per pointer-like argument and a
/// store one Escape; virtual calls charge the per-slot maximum over the
/// methods of the family (ChargedObligation::Override is gone);
/// annotations are trusted or not; null checks of values in memory are
/// forgotten at any call or store; every access to a union member that is
/// not a store is a read; the heat map has only the paid view. Summaries use
/// short keys, names come from USRs, and exports are counts. A function
/// exports at most one obligation in each slot of ExportCounts for a
/// parameter, its calls' included (ExportCounts::capPerSlot); of its own
/// Bounds, Cast and Union obligations for a parameter, the first is exported
/// and the others are charged in its body. A divisor
/// checked against zero is credited (until version 30). The score
/// runs the lifetime safety analysis itself, whatever the warnings: each use
/// of a dangling or invalidated borrow it reports is a Lifetime obligation
/// (trusted until version 30 if a `NODELETE` call, of a function with a body
/// that frees no memory, invalidates it), and what a `WTF::Borrow` borrows is
/// trapped
/// (Mechanism::WebKitBorrow) without the warnings too; only the
/// lifetime-safety credit needs -Wlifetime-safety-use-after-scope. The
/// copies of a function local to its translation unit in a header (a lambda
/// in an inline function, a static function) and the specializations of a
/// template (or of a lambda in one) are charged one fallback per parameter
/// at their definition, the per-slot maximum of theirs, owned by all of
/// them, rather than one per translation unit and specialization. Each
/// translation unit records whether it defines signed overflow (-fwrapv),
/// and whether it drops the aliasing rules (-fno-strict-aliasing); reports
/// note how many do. The Lifetime obligations of reported uses say
/// whether the borrow dangles or is invalidated (Obligation::Reported), which
/// reports show apart. Of the Cast and Union obligations about `this`, only
/// a downcast of `this` itself is exported; the others are charged once in
/// the member function's body, as are a lambda's of its captures. Code under a
/// condition that folds to a constant (`if (verbose)`, `while (0)`) is dead and
/// not charged, and so is what follows a jump in its block (`if (!0) break;`).
/// Version 19: the WebKit audit changes the score (not comparable with version
/// 18). The charges of calls and fallbacks record the roots of their Bounds,
/// Cast and Union exports (ChargedObligation::Roots), so that an allowlist
/// covers what the functions it matches export at every level of forwarding
/// calls. A call passing `this` (or `*this`) to a parameter is not charged the
/// lifetime of the object, which is charged where the callers name it. A
/// function named as a template argument of a template of the scored code is
/// not address-taken there: the specializations call it (or take its address)
/// themselves. Known-non-null analyzes the member initializers of constructors,
/// keeps what the operands of `&&` show where the condition has temporaries,
/// and follows variables a lambda only reads. An extraction configuration
/// (`--ssaf-unsafety-config`) may name the project's never-null, trapped and
/// nullable smart pointers and its guardian functions; translation units record
/// its fingerprint, and the Null obligations its never-null and trapped
/// pointers decide (Mechanism::Configured, ConfiguredTrap) name the class
/// trusted, which reports list with what each decides. The member copies of an
/// implicit copy constructor are given parts of its argument (forwarding it
/// opaquely), and a temporary of class type bound to a reference forwards what
/// it is computed from. Under the WebKit rules, the argument of a guardian (a
/// constructor of the family's smart pointers, `adoptRef`, or a guardian
/// function of the extraction configuration) is decided, as is that of a
/// reference parameter the checkers check. The result of an immediate
/// invocation, and of a static storage wrapper of the extraction configuration
/// given static storage, is static storage; static storage holding no pointers
/// (a string literal, `nullptr`, an immediate invocation whose type points to
/// no type holding pointers) also decides the Opaque Lifetime and Escape
/// exports of an argument (CallArgument::Opaque, ChargedObligation::OpaqueBy),
/// but not the mixed ones (of values that may be others than what is reached
/// through the parameter, until version 21). What a member
/// function does with the object's own storage is charged in its body: a call
/// passing a part of the object (`helper(&m_x)`, CallArgument::ForwardsOpaque
/// for `this`) forwards only the escapes into it, and its casts are charged at
/// the call; a fresh allocation (`malloc`, `new`, an `allocators` function of
/// the extraction configuration) does not depend on the callers, and storing
/// it, or what is only reached through the object into the object, is
/// own-storage; a field the function assigns from a parameter has the
/// parameter's value where it reads it. A boundary function of the extraction
/// configuration (AnnotationKind::Boundary) is charged what it exports at its
/// definition, not at its calls; reports list it. A value that may come from
/// several parameters exports its Lifetime and Escape obligations for each that
/// may pass a pointer, and an argument naming several forwards each
/// (CallArgument::ForwardsAlso); parts that cannot hold a pointer add nothing
/// to what a value depends on.
/// Version 20 (not comparable with version 19): Objective-C object pointers
/// are scored as pointers without Bounds (`p->ivar`, stores, what a callee
/// that is not known may do: CallArgument::IfUnknown `object`, also for a
/// holder of object pointers only). Under ARC, ARC retains every object and
/// block pointer the code has (Mechanism::ObjCArc), and what it does not
/// retain is charged where ARC gets it: each read of `__unsafe_unretained`
/// storage and each `__bridge` of a C pointer is a Lifetime obligation; a
/// store is retained into storage of an object pointer type that is not
/// `__unsafe_unretained`, each value on its own. The WebKit RetainPtr rules
/// protect Core Foundation pointers, and Objective-C objects without ARC
/// (Mechanism::WebKitRetained, conditional). A message (CallKind::Message)
/// charges its receiver one Lifetime obligation and gives its arguments to a
/// method that is not known. All summaries change too (new key "vw"):
/// a mixed value is only exported for, and forwarded to, a parameter that
/// may pass a pointer, and costs a call one obligation with the parameter's
/// Argument export; an integer variable of the
/// function's own adds nothing to what a value depends on; the Bounds of a
/// parameter that is a view knowing its extent (`std::span`, extraction
/// configuration `extent_views`) are its function's, charged once at its
/// definition (CallArgument::ForwardsView), and a static storage wrapper's
/// casts its own; a closure capturing by reference given as a callable wrapper
/// (extraction configuration `callable_wrappers` too), directly or through a
/// local variable, to a parameter taking it over escapes what it captures;
/// under the WebKit rules, the argument of a pointer conversion is decided.
/// Version 21 (not comparable with version 20): what is local is charged once
/// in the body, what the caller passes is the caller's. A value that may be
/// either (ParameterOrigin::Local: `c ? p : heap()`) splits: charged in the
/// body and exported for the parameter (ExportedFor); an argument that may be
/// (CallArgument::ForwardsLocal, key "lc", replacing the mixed exports and key
/// "mx") has the call charged and forwards the parameter. Null pointers, static
/// storage and range-for variables no longer count as local. A call (or a
/// fallback) pays at most one of the Argument and Opaque obligations of a
/// category for an argument: one nothing decides, else both. The calls an
/// implicit constructor makes at a construction share one ordinal, so that
/// they are one call. A part that takes no export (`this` for a Lifetime
/// obligation, a field of it for a cast, a capture of a lambda) is local. A
/// variable only given constants (a null pointer, static storage, `n = 4`) is
/// neither the caller's nor local: what a call given it returns is local.
/// Version 22: every function the scored code defines has a summary, even
/// an empty one, and the result lists them (ChargedEntity::Defined,
/// UnsafetyScoreResult::ListsDefined), so that reports count how many
/// functions are unsafe. A call of a function the link unit defines in
/// another translation unit, whose summary was dropped as empty, is no longer
/// charged as the call of a callee that is not known (what such a callee may
/// do with the object a method is called on): its definition is known, and
/// exports nothing.
/// Version 23: discarding a variable (`(void)p`) only reads it, keeping what
/// is known of it (known-non-null) and the parameter it is; so does a lambda
/// only reading a variable it captures by reference. What a `lifetimebound`
/// accessor of `this` returns is a part of the object (not of a view). A cast
/// removing qualifiers only to convert a pointer to an integer is not
/// counted, nor is a cast a system macro spells with what it converts
/// (`CFSTR("abc")`). An object constructed in a fresh allocation
/// (`new (malloc(n)) T`) is a fresh allocation.
/// Version 24: the extraction configuration may name the classes a tracing
/// garbage collector that scans the stack keeps alive (`gc_managed_types`):
/// the Lifetime obligations of dereferencing, passing and (as the lifetime
/// safety analysis reports) using a pointer to an object of such a class,
/// or of a class derived from one, are discharged (Mechanism::GcManaged,
/// key "lt" value "gc-managed") and not exported; storing it still
/// escapes. It may name classes whose objects only hold static storage
/// (`static_storage_types`): what is obtained from such an object (a field,
/// the pointer or view a member function or conversion called on it
/// returns, the object itself as a value) is static storage, wherever the
/// object is.
/// Version 25: storing the value of a local pointer variable that is only
/// given fresh allocations or null, at least one fresh allocation, and that
/// nothing else changes (its address is not taken, no reference binds it, it
/// is not incremented), is storing a fresh allocation (`T *p = new T; m_p =
/// p;`): Mechanism::FreshAllocation, or Mechanism::Configured.
/// Version 26: the owner invariant covers any object of an owner class, not
/// only `this`: a pointer field of the object (`o.m_ptr`), or what an
/// accessor of the class whose object is `lifetimebound` returns
/// (`s.impl()`, `r.get()`, `*r`, a view), seen through functions only
/// returning their argument, keeps the object's lifetime when the object is
/// alive (a parameter, a local, a temporary, what a pointer points to). The
/// Lifetime obligation of dereferencing it, of accessing through the view,
/// and that a callee exports for it as an argument (CallArgument::Owner,
/// ChargedObligation::LifetimeTrusts, key "lo") are discharged
/// (Mechanism::OwnerInvariant); its Null obligation is not. The extraction
/// configuration may name owner classes (`owner_types`), which discharge no
/// Null obligation, not even of `this->m_ptr`.
/// Version 27: `this` is an alive object in any member function, not only in
/// one of the owner class: its caller pays for the object as for a reference
/// parameter (`p.get()->x` for a field `RefPtr<T> p` of any class). Not in
/// constructors, destructors, and the call operators of lambdas.
/// Version 28: a pointer cast between types of the same representation
/// (integer types but `bool`, enumerations with every value of their
/// underlying type, and structures wrapping one; same size and alignment) is
/// not a Cast obligation when the aliasing rules allow the access (one side
/// is `char`, `unsigned char` or `std::byte`, or they are signed and unsigned
/// variants) or the translation unit drops them (-fno-strict-aliasing,
/// TranslationUnitFacts::RelaxedAliasing, which reports count); a structure
/// is accessed as itself, not as another structure nor, through a character
/// member, as a type other than a character type. The same
/// holds for `std::bit_cast` and `__builtin_bit_cast` between pointers,
/// `reinterpret_cast<T &>`, and the library casts; a bit cast to the same
/// type is none. A cast removing qualifiers that the explicit cast enclosing
/// it adds back (`reinterpret_cast<const U *>(const_cast<T *>(p))`) is not a
/// Cast obligation.
/// Version 29: storing an object of an owner class (of `owner_types`, or
/// annotated outside system code) or a `std::unique_ptr` or
/// `std::shared_ptr` lets none of the pointers it owns escape: its own
/// pointer fields, and what the type arguments of a class of the
/// configuration or a smart pointer (but a deleter) hold; those of an
/// annotated class template may be a container's elements, which still do.
/// Such a store, or of an object holding only owners (a `String` and a
/// `Ref`), is an Escape obligation discharged by Mechanism::OwnerInvariant,
/// naming the outermost owner class stored (none for a standard smart
/// pointer), so the report credits the class with it; one holding a raw
/// pointer, a view or a weak pointer beside them is still charged. What a
/// standard factory (`std::make_unique`, `std::make_shared`) constructs its
/// object from escapes where its result is stored.
/// Version 30: fewer special credits. A divisor checked against zero, a
/// `NODELETE` invalidating a borrow and the invariant of an annotated owner
/// class (for the Null obligations of its own fields) are no longer
/// credited. `noescape` in the type of a pointer to a function or block
/// called is no longer trusted; that of a function or constructor the call
/// names and the link unit does not define still is (listed). Nor is the
/// non-null result the type of a callee no named declaration holds declares
/// (`get_fn()()`). A closure
/// returned that captures a local by reference is one Lifetime obligation
/// where the lifetime safety analysis reports it (the lambda itself, or
/// converted by a system wrapper such as `std::function`), no longer an
/// Escape obligation too; converted by a constructor of another class (a
/// `WTF::Function`), which the analysis does not see through, it is one
/// Escape obligation.
constexpr unsigned UnsafetyScoreAnalysisVersion = 30;

/// A pattern of the configuration: a path or a name (see the file comment).
class ScorePattern {
public:
  enum class Kind { Path, Name };

  static llvm::Expected<ScorePattern> create(llvm::StringRef Text, Kind K);

  llvm::StringRef text() const { return Text; }
  /// What every string it matches starts with.
  llvm::StringRef literalPrefix() const { return Prefix; }
  bool isLiteral() const { return Tokens.empty(); }
  bool match(llvm::StringRef S) const;

private:
  struct Token {
    enum { Literal, Star, DoubleStar, Question } What;
    std::string Text;
  };

  std::string Text;
  char Separator = '/';
  /// The literal part the pattern starts with, unescaped.
  std::string Prefix;
  /// What follows it.
  std::vector<Token> Tokens;
};

struct UnsafetyScoreConfig {
  struct Weights {
    std::array<uint64_t, NumObligationCategories> Category;
    /// The weight of an indirect call.
    uint64_t IndirectBase = 100;

    Weights() { Category.fill(1000); }
    uint64_t of(ObligationCategory C) const {
      return Category[static_cast<unsigned>(C)];
    }
  };

  struct Component {
    std::string Name;
    std::vector<ScorePattern> Paths;
  };

  /// A path an expectations file lists, and where.
  struct ExpectedFile {
    std::string Path;
    std::string Source;
    unsigned Line = 0;
    /// Whether the expectations file it is listed in is optional: it may
    /// list only files of other link units.
    bool Optional = false;
  };

  struct Family {
    Mechanism By;
    std::vector<ScorePattern> ExcludedFiles;
    /// The paths each expectations file lists (with their prefix), by file.
    std::vector<std::pair<std::string, std::vector<ExpectedFile>>> Expectations;
    llvm::StringSet<> ExpectedPaths;
  };

  struct OpenApi {
    bool All = false;
    std::vector<ScorePattern> Paths;
    /// Matched against the readable names of the functions.
    std::vector<ScorePattern> Functions;
  };

  struct AllowlistEntry {
    ScorePattern Name;
    std::optional<ScorePattern> File;
    std::array<bool, NumObligationCategories> Categories = {};
    bool IndirectCalls = false;
    std::vector<std::string> Discharges;
    std::string Justification;
    std::string Owner;

    /// What identifies the entry in reports: its name, and its file if any.
    std::string key() const;
  };

  unsigned Version = 1;
  /// The root as the configuration writes it, and resolved (absolute), or
  /// empty.
  std::string RootAsWritten;
  std::string Root;
  Weights Weight;
  std::vector<Component> Components;
  std::vector<Family> Conditional;
  OpenApi Api;
  std::vector<ScorePattern> Exclude;
  std::vector<AllowlistEntry> Allowlist;

  /// SHA-256 of the configuration file and of the expectations files.
  std::string Fingerprint;
  /// Each section as it was parsed, in a canonical text (the root as
  /// written, the allowlist without justifications and owners, the
  /// expectations files by their SHA-256), keyed by section name.
  std::map<std::string, std::string> SectionTexts;

  /// Reads a file the configuration refers to.
  using FileReader =
      llvm::function_ref<llvm::Expected<std::string>(llvm::StringRef Path)>;

  /// Parses and validates the configuration \p Text of the file \p Path
  /// (named in errors; a relative root is relative to its directory).
  static llvm::Expected<UnsafetyScoreConfig>
  parse(llvm::StringRef Text, llvm::StringRef Path, FileReader Read);

  /// The path of \p File for matching: relative to the root if under it.
  llvm::StringRef relativePath(llvm::StringRef File) const;
  bool isUnderRoot(llvm::StringRef File) const;

  /// \returns the index of the component of \p RelPath, if any, and in
  /// \p Tie another component that matches it as specifically, if any.
  std::optional<unsigned>
  componentOf(llvm::StringRef RelPath,
              std::optional<unsigned> *Tie = nullptr) const;
  bool isExcluded(llvm::StringRef RelPath) const;
  /// \returns whether the conditional mechanism \p M is in force in the file.
  bool isInForce(Mechanism M, llvm::StringRef RelPath) const;
};

/// An amount of obligations and their penalty.
struct ScoreTally {
  uint64_t Obligations = 0;
  uint64_t Penalty = 0;
  void add(uint64_t N, uint64_t P);
  void add(const ScoreTally &O) { add(O.Obligations, O.Penalty); }
  bool operator==(const ScoreTally &O) const {
    return Obligations == O.Obligations && Penalty == O.Penalty;
  }
};

/// One cell of the category × outcome matrix.
struct ScoreCell {
  uint64_t Obligations = 0;
  /// What the obligations cost.
  uint64_t Penalty = 0;
  /// What they would cost if they were unsafe and they do not.
  uint64_t Credit = 0;
  void add(const ScoreCell &O);
};

struct ScoreSection {
  uint64_t Penalty = 0;
  /// Every obligation, whatever its verdict (not the indirect calls).
  uint64_t Obligations = 0;
  /// The obligations that cost: unsafe.
  uint64_t Unsafe = 0;
  /// Category -> outcome ("unsafe", "discharged:<mechanism>",
  /// "trapped:<mechanism>", "allowlisted", "not-counted").
  std::map<std::string, std::map<std::string, ScoreCell>> Matrix;
  /// Outcome -> kind of report ("dangling", "invalidated") -> how many of
  /// the Lifetime obligations of that outcome are uses of borrows the
  /// lifetime safety analysis reports (ChargePart::Reported), shown apart.
  std::map<std::string, std::map<std::string, uint64_t>> ReportedUses;
  /// Conditional family -> what would no longer cost if it were in force
  /// where it is not.
  std::map<std::string, ScoreTally> Counterfactuals;
  /// Charge origin -> what costs: body-fallback is the cost of unknown
  /// callers, api-fallback of the open API, indirect-call of unknown callees
  /// (whose "obligations" are the calls).
  std::map<std::string, ScoreTally> Origins;
  struct {
    uint64_t Calls = 0;
    uint64_t Penalty = 0;
    uint64_t Allowlisted = 0;
  } Indirect;

  void add(const ScoreSection &O);
  /// \returns category -> what costs.
  std::map<std::string, ScoreTally> byCategory() const;
  /// The credit of the cells whose outcome starts with \p OutcomePrefix.
  uint64_t credit(llvm::StringRef OutcomePrefix) const;
};

struct UnsafetyScoreReport {
  /// How many of the functions scored are unsafe (see the file comment).
  struct FunctionCounts {
    /// The functions defined outside excluded files, those of one name
    /// (as Top functions names them) counted once.
    uint64_t Scored = 0;
    /// Those charged something that costs: an unsafe obligation, or an
    /// indirect call. The others are fully safe.
    uint64_t Unsafe = 0;
    /// Category, or "indirect-call", -> how many are charged an unsafe
    /// obligation of it (an indirect call that costs), each category listed.
    std::map<std::string, uint64_t> ByCategory;

    void add(const FunctionCounts &O);
  };
  struct Component {
    std::string Name;
    /// Its charges and those of the components nested in it.
    ScoreSection Total;
    /// Its functions (by the file of their definition) and those of the
    /// components nested in it, if the report counts functions.
    FunctionCounts Functions;
  };
  struct Ranked {
    std::string Name;
    std::string Component;
    uint64_t Penalty = 0;
    uint64_t Unsafe = 0;
  };
  struct AllowlistCredit {
    std::string Key;
    std::string Owner;
    std::vector<std::string> Discharges;
    /// The entities and files of the link unit it matches, and the first
    /// few of their names.
    uint64_t Entities = 0;
    uint64_t Files = 0;
    std::vector<std::string> Examples;
    uint64_t Obligations = 0;
    uint64_t Penalty = 0;
  };
  /// What an owner class is trusted for (Mechanism::OwnerInvariant): the
  /// obligations it discharges (dereferencing what it keeps alive, storing
  /// what it owns), and what they would cost otherwise. The
  /// specializations of a class template share its name and definition, so
  /// they are credited together.
  struct OwnerInvariantCredit {
    /// Its readable name (with its file if it has internal linkage).
    std::string Name;
    /// Where it is defined (relative to the root).
    std::string File;
    unsigned Line = 0;
    unsigned Column = 0;
    uint64_t Obligations = 0;
    uint64_t Penalty = 0;
  };
  /// An annotation of a definition of the link unit, an
  /// owner class, trusted unchecked, or an annotation of code outside the
  /// link unit, trusted unchecked (UnsafetyScoreModel.md, Annotations).
  struct Annotation {
    /// "noescape", "nonnull" (`_Nonnull` or `returns_nonnull` on the result
    /// of a function outside the link unit, or of the type of a pointer to a
    /// function or block; one obligation per call relying on it),
    /// "lifetimebound", "owner" for an owner class, or "never_null" and
    /// "trapped" for a smart pointer of the extraction configuration (one
    /// obligation per dereference it decides), "allocator" for an allocator of
    /// the extraction configuration (one obligation per store of what it
    /// returns).
    std::string Kind;
    /// The readable name of the function (with its file if it has internal
    /// linkage), of the owner class, or of the declaration outside the link
    /// unit trusted (a function, or what holds a pointer to a function).
    std::string Name;
    /// The parameter annotated, if any (not the implicit object parameter,
    /// nor for a declaration outside the link unit, whose parameters are
    /// credited together).
    std::optional<unsigned> Param;
    /// The name of the parameter, if it has one.
    std::string ParamName;
    /// Where it is declared (relative to the root): for an annotation of a
    /// definition, where the function is defined.
    std::string File;
    unsigned Line = 0;
    unsigned Column = 0;
    /// Whether its credit is given.
    bool Trusted = false;
    /// "checked" for a trusted `noescape`, why an untrusted one is not
    /// trusted ("disabled", "fired", "not analyzed" where the analysis does
    /// not run), "unchecked" for a `lifetimebound` or
    /// an owner class, or, for an annotation of code outside the link unit,
    /// "outside-link-unit" (a function the link unit does not define) or
    /// "callee-unknown" (the type of a pointer to a function or block), and
    /// "configured" for an entry of the extraction configuration.
    std::string Check;
    /// For an annotation outside the link unit and an entry of the
    /// extraction configuration: the
    /// obligations outside excluded files it discharges, and what they would
    /// cost otherwise.
    uint64_t Obligations = 0;
    uint64_t Credit = 0;
  };
  /// A boundary function of the extraction configuration charged something
  /// (AnnotationKind::Boundary): what its callers are not charged is
  /// charged in its body. The specializations of a template share a place
  /// and are listed once; overloads are listed apart.
  struct BoundaryFunction {
    std::string Name;
    /// The pattern of `boundary_functions` that matches it.
    std::string Pattern;
    std::string File;
    unsigned Line = 0;
    unsigned Column = 0;
    /// The unsafe obligations charged in it, and their penalty.
    uint64_t Unsafe = 0;
    uint64_t Penalty = 0;
  };
  /// The boundary functions outside excluded files.
  struct Boundaries {
    /// How many definitions (by place) the patterns match.
    unsigned Matched = 0;
    /// The patterns that match some, sorted.
    std::vector<std::string> Patterns;
    /// What is charged in all of them.
    uint64_t Unsafe = 0;
    uint64_t Penalty = 0;
    /// Those charged something, by penalty, then by place and name.
    std::vector<BoundaryFunction> Functions;
  };
  struct Change {
    uint64_t Before = 0;
    uint64_t After = 0;
    int64_t delta() const;
  };
  struct Delta {
    std::string BaselineFingerprint;
    std::string BaselineLinkUnit;
    bool ConfigChanged = false;
    /// The sections of the configuration (SectionTexts) that differ.
    std::vector<std::string> ChangedSections;
    /// The version of the analysis of the baseline, if it is not
    /// UnsafetyScoreAnalysisVersion: the change is then also the analysis'.
    std::optional<unsigned> BaselineAnalysisVersion;
    /// Whether the translation units of the baseline used other extraction
    /// configurations (ExtractionConfigs): the change is then also theirs.
    bool ExtractionConfigChanged = false;
    Change Penalty;
    Change ExcludedPenalty;
    Change AllowlistCredit;
    std::map<std::string, Change> Components;
    std::map<std::string, Change> Categories;
    /// By the key of the entry (AllowlistCredit::Key).
    std::map<std::string, Change> Allowlist;
    /// Of the files and functions either report ranks (TopFiles,
    /// TopFunctions). One a report does not rank costs 0 there if its list
    /// is complete; if the list was cut off (by `Top`), its cost there is
    /// not known and it is left out.
    std::map<std::string, Change> Files;
    std::map<std::string, Change> Functions;
    /// The share of the functions scored that are unsafe ("unsafe"), and
    /// unsafe in each category (FunctionCounts::ByCategory), in hundredths
    /// of a percent, if both reports count functions.
    std::map<std::string, Change> UnsafeFunctionShares;
  };

  /// The link unit, as the tool names it (its input file).
  std::string LinkUnit;
  std::string Fingerprint;
  std::map<std::string, std::string> SectionTexts;
  std::string RootAsWritten;
  UnsafetyScoreConfig::Weights Weight;
  std::vector<std::string> InForce;
  /// How much of the exported API is open: "closed", "partial" (some paths
  /// or functions) or "open".
  std::string OpenApi = "closed";
  /// The translation units of the link unit, as their marker entities count
  /// them (TranslationUnitMarkerUSR).
  unsigned TranslationUnits = 0;
  /// UnsafetyScoreResult::SignedOverflowDefined: how many of them define
  /// signed overflow (-fwrapv), so that their wrapping arithmetic is not
  /// charged. Noted only when not 0.
  unsigned SignedOverflowDefined = 0;
  /// UnsafetyScoreResult::RelaxedAliasing: how many of them drop the
  /// aliasing rules (-fno-strict-aliasing), so that their pointer casts
  /// between integer types of the same representation are not charged.
  /// Noted only when not 0.
  unsigned RelaxedAliasing = 0;
  /// UnsafetyScoreResult::ExtractionConfigs: the extraction configurations
  /// of the translation units (by fingerprint), each with how many
  /// translation units used it. More than one configuration, or some
  /// translation units without one, is warned about. What their entries
  /// decide is listed with the annotations trusted (Annotations, check
  /// "configured").
  std::map<std::string, unsigned> ExtractionConfigs;
  /// UnsafetyScoreResult::SystemRoots: what the translation units trusted
  /// as system code. More than one set is warned about.
  std::vector<SystemRootSet> SystemRoots;

  ScoreSection Total;
  ScoreSection Excluded;
  /// How many functions are unsafe, if the result lists the functions
  /// defined (UnsafetyScoreResult::ListsDefined).
  std::optional<FunctionCounts> Functions;
  /// Sorted by name; parents are made for nested components that have none,
  /// and "(unassigned)" holds the files no component matches.
  std::vector<Component> Components;
  std::vector<Ranked> TopFiles;
  std::vector<Ranked> TopFunctions;
  /// Whether `Top` cut the lists off: more files or functions cost.
  bool TopFilesTruncated = false;
  bool TopFunctionsTruncated = false;
  std::vector<AllowlistCredit> Allowlist;
  /// Sorted by credit, then by name and place.
  std::vector<OwnerInvariantCredit> OwnerInvariants;
  /// The annotations outside excluded files: trusted ones first (owner
  /// classes among them), then untrusted ones, each sorted by place, kind,
  /// name and parameter. The specializations of a template share a place
  /// and are listed once, trusted if any is.
  std::vector<Annotation> Annotations;
  Boundaries Boundary;
  std::vector<std::string> Warnings;
  std::optional<Delta> Compared;
};

/// \returns the readable name of the entity whose USR is \p USR, as
/// reports name entities and allowlists match them: its enclosing
/// namespaces, classes and functions and its own name, separated by "::",
/// without template arguments, parameters or the inline namespace of the
/// library's ABI (`std::__1`), so that every specialization and overload of
/// a function shares it. Unnamed scopes are "(anonymous namespace)",
/// "(lambda)" and "(anonymous)", and a conversion function is
/// "operator (conversion)". A USR does not always say where a record named
/// in a template argument ends, so the name of an entity of a template
/// specialized with a lambda may have more scopes; empty if nothing is
/// understood. The file of a declaration with internal linkage is dropped.
/// \p Suffix is that of the entity name: for a parameter, whose USR is its
/// function's, its index from 1, named "(parameter N)" with N from 0.
std::string getReadableNameFromUSR(llvm::StringRef USR,
                                   llvm::StringRef Suffix = "");

/// \returns the names of the entities of \p Result, indexed like
/// Result.Entities: the name getReadableNameFromUSR decodes from their
/// entity name in \p Ids.
std::vector<std::string> nameEntitiesFromUSRs(const UnsafetyScoreResult &Result,
                                              const EntityIdTable &Ids);

/// Computes the report of \p Result under \p Config, its entities named
/// \p Names (as nameEntitiesFromUSRs names them), or else by
/// ChargedEntity::Name. Only the \p Top files and functions that cost the
/// most are kept, all if 0. Fails if no line of an expectations file matches
/// a file of the result. Also fills \p HeatMap, if given (see
/// UnsafetyScoreHeatMap.h).
llvm::Expected<UnsafetyScoreReport>
computeUnsafetyScoreReport(const UnsafetyScoreResult &Result,
                           const UnsafetyScoreConfig &Config, unsigned Top,
                           UnsafetyScoreHeatMap *HeatMap = nullptr,
                           llvm::ArrayRef<std::string> Names = {});

/// Compares \p Report with the report \p Baseline (in JSON, as toJSON writes
/// it) and records the changes in Report.Compared.
llvm::Error compareWithBaseline(UnsafetyScoreReport &Report,
                                const llvm::json::Value &Baseline);

/// The report in JSON. 64-bit amounts (obligations, penalties, credits, in
/// millipoints) are strings of decimal digits, as JSON numbers above 2^53 are
/// not exact everywhere; deltas are strings with a sign.
llvm::json::Value toJSON(const UnsafetyScoreReport &Report);

/// The report for humans: points with three decimals.
void printText(llvm::raw_ostream &OS, const UnsafetyScoreReport &Report);

} // namespace clang::ssaf

#endif // LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREREPORT_H
