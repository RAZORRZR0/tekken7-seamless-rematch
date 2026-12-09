# Contributing

## Game addresses: signatures only
- Never hardcode a game address (RVA, VA or absolute offset). Locate every function, call site and global with a
  byte signature (`FindUnique` over `.text`, `?` for wildcards), then follow rel32/RIP-relative operands from the
  match to reach the target.
- A signature must match exactly once in the supported exe; `FindUnique` returns NULL on zero or several matches.
  Wildcard every relocatable operand (rel32 calls, RIP displacements) and keep enough fixed bytes to stay unique.
- Not found -> log it and disable that feature (fall back to the game's normal behaviour). Never crash or guess.
- Reverse-engineering notes and comments may cite addresses for reference; code must not depend on them.
- `tools/siggen.py <exe> name=VA ...` prints the shortest unique signature for an address (wildcards included).
- Every new signature is covered by the smoke test (`build.bat smoke <exe>`), which must still print PASS.
