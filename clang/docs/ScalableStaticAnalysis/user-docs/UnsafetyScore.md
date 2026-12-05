# Unsafety Score

:::{WARNING}
The analysis is experimental and changes often. This page describes analysis
version 9 (`UnsafetyScoreAnalysisVersion`). The header comments of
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
      [--link-unit=<name>] [--heatmap=<dir>] [--top=N] [-o report.txt]
```

Always extract `VirtualMethod` together with `UnsafetyScore`: the
whole-program step uses it to resolve virtual calls. For large link units,
`--ssaf-unsafety-detail=metric` records the score without locations (see
[Metric-only summaries](#metric-only-summaries)).

The options of `clang-ssaf-unsafety-report` are:

| Option | Effect |
|---|---|
| `--config=<file>` | The project's [configuration](#configuration). Without it, the defaults apply. |
| `--format=json` (default), `--format=text`, `--text` | The report format. The JSON report is the source of truth; use it as the baseline of later runs. The text report is a view of it for people. |
| `--baseline=<report.json>` | Compare with an earlier JSON report (see [Baselines](#baselines)). |
| `--link-unit=<name>` | The name of the link unit in the report. The default is the stem of the input file name. |
| `--heatmap=<dir>` | Also write a [heat map](#heat-map) to this directory. |
| `--top=N` | How many files and functions to rank. The default is 10; 0 ranks all. |
| `-o <file>` | The output file. The default is standard output. |

The compiler flags used for extraction matter. A sanitizer, `-ftrapv`, the
hardening mode of the standard library, `-Wlifetime-safety`,
`-Wunsafe-buffer-usage` and the sysroot all change verdicts (see
[Verdicts and mechanisms](UnsafetyScoreModel.md#verdicts-and-mechanisms)).
Extract with the flags of the build you ship.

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
  - family: webkit-ref-counted          # or webkit-checked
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

Patterns: `*` matches any characters except the separator (`/` in paths, `:`
in names, so `mylib::*` matches `mylib::RefPtr` but not
`mylib::RefPtr::get`), `**` matches any characters, `?` matches one character
except the separator, and `\` escapes. Nothing else is special.

An allowlist entry matches a charge if it matches every owner of the charge,
or the callee of a call or fallback (the function the call names). Matching
the callee covers all of the charge, including what the callee forwards its
parameters to: allowlisting a wrapper also trusts what it passes on.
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
  force, whether the API is open, the number of translation units, and the
  system root sets.
- **Total**: the penalty, the category × outcome matrix (penalty and credit in
  each cell), counterfactuals (what a family would save if it
  were in force), and the cost by origin (`body`, `call`, `body-fallback`,
  `api-fallback`, `indirect-call`).
- **Components**, **Top files** and **Top functions**: a charge is attributed
  to the functions whose code contains it. Fallbacks are attributed to the
  function itself. `--top` sets how many files and functions are ranked.
- **Allowlist**, **Owner invariants (trusted)**, **Trusted annotations** and
  **Untrusted annotations (credit withdrawn)**: the review surface for trust.
  Annotations of code outside the link unit, trusted unchecked, are listed
  among the trusted ones with what they discharge.
- **Excluded**: what `exclude` removed.
- **Warnings**: configuration patterns that match nothing, differing system
  root sets, and deprecated configuration keys.
- **Change from the baseline**: the totals before and after, the changed
  configuration sections, and the change of each category, component,
  allowlist entry, and ranked file and function.

[Reductions to audit](UnsafetyScoreModel.md#reductions-to-audit) lists, for
each change that lowers the score without changing code, where it shows in the
report.

### Heat map

`--heatmap=<dir>` writes `paid.info` (LCOV, where hits are points rounded
up), `heatmap.sarif`, and `treemap.json`. These contain exactly what costs in
the score, where it is charged: a body obligation where it is, a call at the
call, a fallback at the definition. Use it to find where to add checks or
annotations. It needs full summaries: the report fails for metric-only ones.

### Baselines

Keep the JSON report of the main branch as a baseline. The delta compares
the penalty, the excluded penalty and the allowlist credit, the penalty of
each category and component, the credit of each allowlist entry (by its
name and file), and the penalty of each file and function either report
ranks. A file or function that a report does not rank costs 0 there if the
report ranks all that cost; if `--top` cut its list off, the entry is left
out of the delta, as its cost there is not known. Files and functions are
compared by name: a renamed one shows as a drop of the old name and a rise
of the new one. The delta lists the configuration sections whose canonical
text changed, by name, and warns if the baseline is of another analysis
version, whose changes are then mixed with those of the code. It does not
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
| `o` | obligations | `ks` | categories | `t` | this (the implicit object's argument) |
| `x` | calls | `p` | param | `fw` | forwards |
| `d` | definition | `ps` | params | `op` | opaque |
| `fi` | file (an index into `fs`) | `ex` | export | `u` | unknown |
| `l` | line | `f` | callee | `lt` | lifetime |
| `c` | column | `n` | ordinal | `es` | escape |
| `e` | expansion | `cnt` | count | `in` | into |
| `ne` | noescape | `nn` | nonnull_result | `ec` | export counts |
| `tl` | tally | `tlx` | other tallies | `g` | group (shared code) |

A summary does not name its entity: the id table of the summary file has
its USR, from which reports decode the name. What a function exports to its
callers is counted, not located: `ec` has a row for each parameter (`p`) or
set of parameters (`ps`) with the count of each kind of export (`lifetime`,
`lifetime-opaque`, `bounds`, `cast`, `union`, `escape`, `escape-opaque`,
`escape-into`), as the calls are where exports are charged (and where the
heat map shows them). Only the escapes of a `noescape` parameter stay
located obligations.

A [metric-only](#metric-only-summaries) summary has `tl` instead of `o`:
the obligations of the body counted by category, then by outcome
(`"null": {"unsafe": 2, "known-non-null": 1}`), with those that trust a
declaration, are decided conditionally or are the escapes of a `noescape`
parameter in `tlx`. `g` names the code an instantiation shares with the
others of its template. Calls and definitions have no `l`, `c` or `e`; the
`n` of a call is its position in the body.

The whole-program result (`wpa.json`) uses the same short keys for
locations, `f`, `p`, `k`, `fw`, `lt`, `es`, `in`, `cnt` and `g`. The format
is described in full in `UnsafetyScoreFormat.cpp`.

## Metric-only summaries

`--ssaf-unsafety-detail=metric` (the default is `full`) makes the extractor
record the score without where it comes from: each function's body is a
tally of its obligations by category and outcome, and nothing is located
but by the file of its definition. The UnsafetyScore summaries are about a
fifth smaller (the calls, with what each argument knows, are most of what
is left), and every report but
the [heat map](#heat-map), which needs lines, works the same: totals,
categories, components, top files and functions, allowlists, exclusions
(by the file of each function's definition) and baselines.

Without locations, copies of one piece of code are recognized by what has
them. Copies of one function in several translation units are merged by
the linker, each count of the tally being the larger. The instantiations of
a template, the lambdas they define, and the copies of a `static` function
of a header name the code they share, which is counted once: each count is
the largest of theirs, and their calls at the same position in the body are
one call. So instantiating a template more often does not change the score,
as with locations; but an instantiation with more of something (a branch of
`if constexpr`, a longer parameter pack, a call that only some
instantiations make, which moves the positions of the calls after it)
counts the larger, not what each location has, and an obligation that one
instantiation decides and another does not counts in both outcomes. On five
of LLVM's translation units the totals differ by at most 0.1% (pack
expansions in `hash_combine` and calls that only some instantiations make).

All translation units of a link unit must be extracted with the same
detail: the whole-program step rejects a mix.
