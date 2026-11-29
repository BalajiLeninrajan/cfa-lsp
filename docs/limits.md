# Limits

- A check runs the translator over the file and every header it includes.
  The translator skips the bodies of the functions in libcfa and system
  headers (`skipSystemBodies`), which makes a check of a cs343 assignment 2
  to 4 times faster, and before resolving it drops the declarations of the
  prelude, libcfa and system headers that the file can't reach
  (`pruneSystemDecls`). It still parses every declaration in them and runs
  the passes before `Resolve` over them. `stopAfterResolve` cuts a further
  part of the time. [persistent-translator.md](persistent-translator.md)
  describes how a long-running translator could avoid re-reading the
  headers on every check.
- With `skipSystemBodies`, an error that your code causes inside a libcfa
  function body (a macro or an overload declared before the `#include` that
  breaks the header) is not reported. Set it to `false` to get those back.
- With `pruneSystemDecls`, a library declaration that the file can't reach
  is not resolved, so an error your code causes in one (a macro that breaks
  its type) is not reported either. Completion and hover still list these
  declarations. The long explanations of resolver errors number type
  variables across the whole unit (`_12_3_T`), and those numbers are
  smaller than without it. Those explanations can also list alternatives
  of the same cost in another order, which can change the order of the
  candidates in the message the server shows. It prunes libcfa and system
  headers only while `skipSystemBodies` is on, and only the prelude when
  it is off. Set it to `false` to get the old behaviour back.
- Each file is checked on its own. Open headers are checked as if they were
  the main file.
- The index matches declarations by location. A function declared separately
  in two `.cfa` files, without a shared header, is two functions to it, so
  references and call hierarchy show only one side. Rename refuses such a
  name.
- The index reads files from disk, so a file changed outside the editor is
  only picked up on the next save or watched-file notification.
- An unsaved header is found through the include path. A header on disk that
  includes it with `#include "..."` from the same directory still reads the
  copy on disk.
- A few macro expansions can't be redone (see
  [how-it-works.md](how-it-works.md#columns)), so a name from the macro's
  body that is also written in the arguments maps to the argument:
  `__VA_OPT__` when the variable arguments are there but expand to nothing,
  where gcc versions differ, a body with `_Pragma`, and a macro that
  `#pragma pop_macro` brings back. cpp's `-dD` output has no `#define` for
  that, so the macro looks undefined after it.
- A `#line` right after a `#define` or `#undef` that gives the number of the
  code line before the directive looks like a directive inside a macro's
  arguments (see [how-it-works.md](how-it-works.md#columns)). The two lines
  are joined, so the tokens after the `#line` map to the line before it.
- Uses inside macro bodies have no references. Inside a `cofor` body, uses of
  the loop variable have none either: they name the copy the translator makes
  in the function it generates for the body.
- Rename of a name declared in a header or used in other files needs the
  index, and is refused until the index has checked every file, while the
  walk was cut short by the limits above, and when the name appears in a file
  whose check failed. Without the index, rename works within one file and
  refuses such names. It always refuses names declared
  in libcfa or the prelude, operators, names used in a macro body, and names
  spelled somewhere the dump has no reference for, such as a designator, an
  array dimension in a typedef, cast or `sizeof`, an `#if 0` block or a
  function that failed to resolve. It does not check whether the new name
  clashes with another one in scope.
- Completion does not know about type-only contexts, `inline` member
  embedding or qualified enumerators (`Colour.Red`). libcfa names containing
  `$` are hidden unless the prefix has a `$`.
- Type and signature text comes from the translator's pretty printer, so it
  can differ from what you wrote (`Fib &f`, assertions left out).
- A check reads the buffer and unsaved headers without their `#line`
  directives. After one, `__LINE__` and `__FILE__` give the real line and
  file in the check, not the values the directive sets. Compiling the file
  still gives the directive's values.
- A header read from disk keeps its `#line` directives, and so does an
  unsaved header that cpp finds on disk. When cpp reads it from the overlay
  too, the overlay copy keeps them as well. A main file that cpp also reads
  from disk, through `#include __FILE__` or a header that includes it back,
  keeps them in the buffer too. The buffer also keeps a `#line` whose number comes from a macro, and a `# N "file"`
  linemarker with flags. The server maps the translator's positions after
  one of these back to the real lines, but treats one in an `#if 0` block as
  if cpp had obeyed it, ignores one whose number comes from a macro, and
  gcc's messages after one give the directive's numbers.
- The server doesn't read a directive spelled with the `%:` digraph, so a
  `%:line` stays in the buffer and moves the lines after it.
- If the translator fails an internal assertion or crashes, the check reports
  `internal translator error` on line 1, and unless the crash came after
  resolution the previous results stay in use.
- The formatter carries on after `#endif` from the end of an `#if`'s first
  branch. When the branches leave different numbers of braces open, the lines
  after `#endif` are indented for the first branch.
- The `#include` fix knows the names declared at file scope in the `.hfa`
  files of `<prefix>/include/cfa` and its `concurrency/` and `collections/`
  directories, found by scanning their tokens, so names that only a macro
  declares are missing.
