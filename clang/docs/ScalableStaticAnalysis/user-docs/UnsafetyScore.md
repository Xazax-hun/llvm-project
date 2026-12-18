# Unsafety Score

:::{WARNING}
The analysis is experimental and changes often. This page describes analysis
version 31 (`UnsafetyScoreAnalysisVersion`). The header comments of
`clang/include/clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/` are the
reference; if this page and the code disagree, the code is right.
:::

The UnsafetyScore analysis counts the operations in a C or C++ code base whose
behavior may be undefined and that nothing proves safe. The result is a
penalty, in points, for each *link unit* (a library or an executable), with a
breakdown that reviewers can audit. The penalty can be compared with a
baseline, so you can track it over time.

This page is for two groups of readers:

- engineers who use the score on a code base and want to know what lowers it,
  and
- reviewers who audit a change that lowers the score and must decide whether
  the reduction is real.

This page explains how to run the analysis, configure it and read its report.
What the score counts, where each count is charged, and the known limitations
are described in [Unsafety Score Model](UnsafetyScoreModel.md).

## Pipeline

The score is computed in four steps. Each step is a separate tool, so the
extraction can run inside the normal build.

```bash
# 1. Extract one summary per translation unit (it can run during the build, with -c).
clang -fsyntax-only <the usual flags> \
      --ssaf-extract-summaries=UnsafetyScore,VirtualMethod \
      --ssaf-compilation-unit-id=<id> \
      --ssaf-tu-summary-file=tu.json x.cpp

# 2. Link the summaries of one link unit.
clang-ssaf-linker tu1.json tu2.json ... -o lu.json

# 3. Run the whole-program step. It does not depend on the configuration.
clang-ssaf-analyzer lu.json -o wpa.json -a UnsafetyScoreResult

# 4. Apply the project's configuration and write a report.
clang-ssaf-unsafety-report wpa.json --config=score.yaml --text \
      [--baseline=old-report.json] \
      [--link-unit=<name>] [--heatmap=<file.sarif>] [--top=N] [-o report.txt]
```

Always extract `VirtualMethod` together with `UnsafetyScore`: the
whole-program step uses it to resolve virtual calls.

`--ssaf-unsafety-config=<file>` tells the extractor what it may know of the
project's own library: smart pointers that are never null, that trap on a
null dereference or whose null checks are followed, functions returning
a guardian of their argument, functions (literal operators among them)
whose result points into what their argument does, and functions that
return a fresh allocation (`allocators`) or are a boundary, charged at
their definition rather than at their calls (`boundary_functions`), classes
a garbage collector keeps alive (`gc_managed_types`), classes whose
objects only hold static storage (`static_storage_types`) and classes
that keep alive what their pointer fields point to (`owner_types`, see
[The project's library](UnsafetyScoreModel.md#the-projects-library)). Use the
same file for every translation unit: the report shows its fingerprint and
the entries it trusted, and warns if the translation units differ.

The options of `clang-ssaf-unsafety-report` are:

| Option | Effect |
|---|---|
| `--config=<file>` | The project's [configuration](#configuration). Without it, the defaults apply. |
| `--format=json` (default), `--format=text`, `--text` | The report format. The JSON report is the source of truth; use it as the baseline of later runs. The text report is a view of it for people. |
| `--baseline=<report.json>` | Compare with an earlier JSON report (see [Baselines](#baselines)). |
| `--link-unit=<name>` | The name of the link unit in the report. The default is the stem of the input file name. |
| `--heatmap=<file>` | Also write a [heat map](#heat-map) to this file (SARIF). |
| `--top=N` | How many files and functions to rank. The default is 10; 0 ranks all. |
| `-o <file>` | The output file. The default is standard output. |

The compiler flags used for extraction matter. A sanitizer, `-ftrapv`, the
hardening mode of the standard library, `-Wlifetime-safety`,
`-Wunsafe-buffer-usage` and the sysroot all change verdicts (see
[Verdicts and mechanisms](UnsafetyScoreModel.md#verdicts-and-mechanisms)).
Extract with the flags of the build you ship. The score runs the lifetime
safety analysis itself whatever the warnings and the analysis' flags, so
enabling `-Wlifetime-safety` only adds credit (but with the experimental
`-flifetime-safety-inference`, see
[Invalidation](UnsafetyScoreModel.md#invalidation)).

## Configuration

The report applies a reviewed YAML file checked into the project. The
whole-program result does not depend on it. Every key is validated: an
unknown or repeated key, a missing `version`, `justification` or `owner`, an
unknown category or family, or a repeated component, family or allowlist
entry is an error. The report records a SHA-256 fingerprint of the file and
of the expectations files it reads, and each section in a canonical text.

```yaml
version: 1
root: ../..                     # relative to the directory of this file
weights: { default: 1000, categories: { bounds: 1500 }, indirect_call: { base: 100 } }
components:
  - { name: Core, paths: [ "src/core/**" ] }
  - { name: Core/net, paths: [ "src/core/net/**" ] }
conditional:
  - family: webkit-ref-counted          # or webkit-checked, webkit-retained
    excluded_files: [ "src/core/legacy/*.cpp" ]
    expectations:
      - { file: tools/checker/RefCountedExpectations, prefix: src/core/ }
open_api: { all: false, paths: [ "src/api/**" ], functions: [ "mylib::api::*" ] }
exclude: [ "third_party/**" ]
allowlist:
  - name: mylib::RefPtr                 # qualified, no template args; covers members and lambdas
    discharges: [ null, lifetime ]      # categories, or indirect-call
    justification: Checks for null and keeps the object alive.
    owner: security-team
```

`root` is the directory that paths in the configuration are relative to. A
relative `root` is relative to the directory of the configuration file, not to
the current directory. Path patterns match the path of a file relative to the
root, or its absolute path if it is not under the root; the report warns how
many files are not. Without `root`, patterns match absolute paths, and the
files that the configuration reads (expectations files) are relative to the
directory of the configuration file.

| Section | Effect on the score |
|---|---|
| `weights` | Price of each category and of an indirect call, in millipoints. |
| `components` | Grouping only. A file belongs to the component whose matching pattern has the longest literal prefix. |
| `conditional` | Where the WebKit mechanisms are in force: everywhere, except `excluded_files` and the files listed in expectations files. |
| `open_api` | Whether `api-fallback` charges count. Closed (the default) trusts callers outside the link unit. |
| `exclude` | Moves charges in matching files to the Excluded section. |
| `allowlist` | Credits unsafe parts in the listed categories (see below). |

Patterns are those of `llvm::GlobPattern`, as the `boundary_functions` of
the extraction configuration: `*` matches any characters (`/` and `:`
included, so `src/*` matches the files of subdirectories too), `?` one
character, `[...]` one of a set, and `\` escapes (`operator\[\]`). An
allowlist name matches an entity if it matches its name or an enclosing
scope, so `mylib::RefPtr` covers `mylib::RefPtr::get`; its leading scope
must be literal.

An allowlist entry matches a charge if it matches every owner of the charge
(for a fallback, every function defined where it is charged: the
specializations of a template, or the copies of a lambda in a header), or
the callee of a call (the function the call names). Matching
the callee covers all of the charge, including what the callee forwards its
parameters to: allowlisting a wrapper also trusts what it passes on.
A Bounds, Cast or Union export is also covered wherever it is charged when
entries match every function it comes from (the first of them in the
configuration is credited) (its roots, the functions
whose own obligation it is, through any number of forwarding calls; at most
16): allowlisting `WTF::dynamicDowncast` covers the calls of a helper that
downcasts its parameter with it, and of the helpers calling that one, but
not if the export also comes from a cast the entry does not match. (A
trusted function in the middle of such a chain covers only its own calls.)
Entities with internal linkage need `file`, which an entity matches by the
file of its definition (a function or class without a definition in the
link unit has no file).

The names are decoded from the USRs of the entities (summaries do not
record them): their enclosing namespaces, classes and functions and their
own name, without template arguments, parameters or `std::__1`. A USR does
not say which namespaces are inline, so other inline namespaces stay in the
name (`ns::v1::f`), and where a template is specialized with a member class
of another specialization or with a lambda, the name may have an extra
scope.

An expectations file lists one path per line under its `prefix`; `#` starts a
comment. Set `optional: true` on an expectations file that a configuration
shared by several link units lists for other link units.

The report warns when a pattern or path matches no file of the link unit:

- an `excluded_files` or `exclude` pattern that matches no file;
- a line of an expectations file that names no file;
- an optional expectations file none of whose lines names a file.

If no line of a non-optional expectations file names a file of the link unit,
the report fails: the `prefix` is probably wrong.

## Reading the report

- **Header**: the configuration fingerprint, the conditional mechanisms in
  force, whether the API is open, the number of translation units, the
  system root sets, and, if any translation unit is compiled with `-fwrapv`,
  how many (their wrapping signed arithmetic is not charged; JSON
  `wrapv_translation_units`), if any is compiled with `-fno-strict-aliasing`,
  how many (their pointer casts between integer types of the same
  representation are not charged; JSON
  `no_strict_aliasing_translation_units`), and the extraction configurations (JSON
  `extraction_configs`).
- **Total**: the penalty, the category × outcome matrix (penalty and credit in
  each cell; the indirect calls are its `indirect-call` row, whose outcomes
  are `unsafe` and `allowlisted`), and the cost by origin (`body`, `call`,
  `body-fallback`, `api-fallback`, `indirect-call`). The penalty of a
  category is that of its `unsafe` cell.
- **Functions**: how many functions the link unit scores and how many are
  unsafe, in total and for each category (JSON `functions`: `scored`,
  `unsafe`, `safe`, `unsafe_percent` and `safe_percent`, and, for each
  category and `indirect-call`, `unsafe` and `percent`; percentages are
  strings with two decimals). The functions counted are those defined in
  the scored code (not system code) outside excluded files, each name
  counted once as **Top functions** names them: the specializations of a
  template, the copies of a static function of a header and the overloads
  of a name are one function. A function is unsafe in a category if
  something of that category that costs (not discharged, trapped,
  allowlisted or not counted) is charged in its code, at its calls or at
  its definition (fallbacks); unsafe if it is unsafe in some category or
  has an indirect call that costs; fully safe otherwise. Each component
  gives its own counts, by the file of the definition.
- **Components**, **Top files** and **Top functions**: a charge is attributed
  to the functions whose code contains it. Fallbacks are attributed to the
  function itself (one charge for all its specializations and copies).
  `--top` sets how many files and functions are ranked.
- **Allowlist**, **Owner invariants (trusted)**, **Trusted annotations** and
  **Untrusted annotations (credit withdrawn)**: the review surface for trust.
  Annotations of code outside the link unit, trusted unchecked, and the
  never-null and trapped smart pointers and allocators of the extraction
  configuration are listed among the trusted ones with what they discharge;
  the owner classes are listed once, under owner invariants. The untrusted
  annotations, which credit nothing, are counted by kind and reason (JSON
  `annotations.untrusted`: `kind`, `check`, `count`).
- **Boundary functions**: how many definitions the `boundary_functions`
  patterns of the extraction configuration match, which patterns, and what
  is charged in them, then each charged something (overloads apart) with
  the pattern matching it and what is charged in it (the JSON's
  `boundaries`: `matched`, `patterns`, `obligations`, `penalty` and
  `functions`), as their callers are not charged it.
- **Excluded**: what `exclude` removed: the penalty and the unsafe
  obligations (and indirect calls) of the excluded files.
- **Warnings**: configuration patterns that match nothing, differing
  system root sets, files outside the root, a `boundary_functions` pattern
  that is `*` or matches more than a tenth of the functions charged or
  matched, and amounts saturated at 2^64-1.
- **Change from the baseline**: the totals before and after, the changed
  configuration sections, and the change of each category and component.

[Reductions to audit](UnsafetyScoreModel.md#reductions-to-audit) lists, for
each change that lowers the score without changing code, where it shows in the
report.

### Heat map

`--heatmap=<file>` writes a SARIF 2.1.0 document with one result per line
that costs, whose rule is the category that costs the most there. It holds
exactly what costs in the score, where it is charged: a body obligation
where it is, a call at the call, a fallback at the definition. Use it in an
editor or a code review tool to find where to add checks or annotations.

### Baselines

Keep the JSON report of the main branch as a baseline (of the same report
version). The delta compares the penalty, the excluded penalty and the
allowlist credit, and the penalty of each category and component. To
compare files, functions or allowlist entries, compare two `--top=0` JSON
reports. The delta lists the configuration sections whose canonical
text changed, by name, and warns if the baseline is of another analysis
version, whose changes are then mixed with those of the code, and notes if
other extraction configurations were used (or some translation units used
none). It does not compare the system roots: compare the `system roots`
lines of the two reports. It does not
try to say what explains the change: to separate a configuration change
from a code change, compare reports that differ in one of them only.

## Reading summaries

The summaries are JSON; `clang-ssaf-format --encoding --pretty tu.json -o
tu.pretty.json` writes one indented. To keep them small, the keys a
summary has most often are short, while values stay words (categories,
mechanisms, kinds) and rare keys keep their names:

| Key | Stands for | Key | Stands for | Key | Stands for |
|---|---|---|---|---|---|
| `fs` | files | `k` | category | `a` | args |
| `o` | obligations | `p` | param | `t` | this (the implicit object's argument) |
| `x` | calls | `ec` | export counts | `fw` | forwards |
| `d` | definition | `ex` | export | `op` | opaque |
| `fi` | file (in `d`, the entity of the file if there is no `fs`; elsewhere an index into `fs`) | `f` | callee | `u` | unknown |
| `l` | line | `n` | ordinal | `lt` | lifetime |
| `c` | column | `ne` | noescape | `es` | escape |
| `e` | expansion | `lv` | lifetime vouched (of a definition) | `in` | into |
| `lc` | local (may also be a value of the caller's own: the call is charged too) | `fa` | forwards also (other parameters forwarded) | `oq` | what decides the Opaque exports |
| `vw` | forwards a view (its Bounds exports charged at the call) | | | | |

A summary does not name its entity: the id table of the summary file has
its USR, from which reports decode the name. What a function exports to its
callers is counted, not located: `ec` has a row for each parameter (`p`)
with the count of each kind of export (`lifetime`,
`lifetime-opaque`, `bounds`, `cast`, `union`, `escape`, `escape-opaque`,
`escape-into`), as the calls are where exports are charged (and where the
heat map shows them). Only the escapes of a `noescape` parameter stay
located obligations.

An argument of a call (in `a`, or `t`) that only forwards a parameter of
the caller is written as that parameter, `0` for `{"fw": 0}` and `"this"`
for `{"fw": "this"}`, and one that is only storage of the caller's own as
`"own"` for `{"in": "own-storage"}`. `{"fw": "this", "op": true}` forwards
a part of the object (`&m_x`): only what the callee stores in it. `fa`
lists the other parameters an argument forwards (of the Lifetime and Escape
exports, with `mx`). A function's summary that refers to
one file only has no `fs`: the `fi` of its definition (`d`) is the entity
of the file instead of an index. Keys whose value would be empty (`o`, `fs`)
or default (`n`, `by`, `fi` of the first file, `kind` of a direct call,
`visibility` "discardable") are omitted; an expansion key (`e`) is 16
hexadecimal digits. The readers also take the long forms, and check what
the analysis relies on (types, names, indices, entity ids), not that a
file is canonical.

The whole-program result (`wpa.json`) has `files` (paths), `counts` (rows
of export slots that charges share), `owners` (sets of entities that
charges share), `entities` (with the file of their definition, `defined`,
and where an owner class or a declaration trusted unchecked is), `charges`
(sorted by key; a charge has its origin, location, category and verdict
for a body obligation, or its `counts` row, parameter, callee, `roots` and
what its argument knows for a call or a fallback, and its `owners`),
`annotations`, `system_roots`, `extraction_configs` and the counts of
translation units with `-fwrapv` and `-fno-strict-aliasing`. It uses the
same short keys for locations, `f`, `p`, `k`, `fw`, `lt`, `es`, `in` and
`oq`.
