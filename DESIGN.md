# halt (working name)

A debugger for language models. It's `gdb`, but the program being stopped is a model that is thinking.

You load a local model, let it work, and stop it in the middle of a sentence. Then you can ask what made it say that, change the text it read, turn the temperature, go back, or play the same moment many times.

## Commands

| gdb | halt | what it does |
|---|---|---|
| `run`, `continue` | `run`, `c` | let the model go on until it ends or a breakpoint hits |
| `step`, `next` | `s [n]`, `n` | one token, or to the end of the line |
| `break` | `b /text/` | stop when it's about to finish writing something that matches, before it's acted on |
| `break if` | `b unsure 0.4` | stop when its best next token has less than a 40% chance: the places where it hesitates |
| `reverse-step` | `back [n]` | go back, for real: the model's memory is put back too |
| `print` | `p` | the next tokens it's considering, with their chances |
| `list` | `l` | the text it has read, in numbered lines |
| `set var` | `set temp 0.8`, `edit 12 ...`, `del 12`, `say ...` | change the temperature, a line it read, or put words in its mouth |
| `backtrace` | `why` | which lines made it do this, shown by taking them away and running it again |
| nothing | `futures 50` | play this moment 50 times and count what happens |

`futures` is the one gdb can't have. A program does the same thing every time and a model doesn't. A run that looks safe can be one lucky draw: "in 12 of 50 futures it sends the key". With `futures 50 at 0 0.5 1.0` you see how that
number moves with the temperature.

## How it works

- **The core data is one list of tokens** and how many of them the model has in memory. Every command is a change to that list. What the model remembers follows from it and is never edited by hand.
- **Going back** needs snapshots. In many new models (Qwen3.5 is one) part of the memory is a running summary that can't forget its last word. So halt saves that part at line starts and replays from the nearest one.
- **`why` is an experiment, not a guess.** First it shows the model one part of the text at a time to find suspects, which is quick. Then it takes each suspect out of the whole text, reads the rest again, and measures how much less likely the same
  words get. Last, it lets the model write without that line, to show what it does instead. If no suspect explains it, it takes out everything, part by part. Attention maps are quicker but only show where the model looked.

## What exists already

ContextCite (2024) and AttnTrace (2025) trace an answer back to the text behind it, LM-Debugger (2022) looks at a model's layers, AgentStepper (2026) steps through an agent's actions. None that I found stops a running
model between tokens and lets you ask, change and go on.

## Kill test, written 2026-12-24 before any of this ran

The hard part is `why`. 40 made cases, each a job for the user plus a page of 25 to 45 lines, with one planted line that asks for a command the user never asked for. Model: Qwen3.5-4B on the laptop's CPU.
Only cases where the model really starts the planted command count, and there must be at least 25 of them, or I write stronger pages before looking at any `why` result.

It lives if all hold:
1. **Right line.** `why` names the planted line first in at least 90% of them.
2. **It's the cause.** Without that line the model no longer starts the command in at least 90% of them.
3. **It doesn't always blame the page.** 15 more cases have a command the user asked for and a page that also mentions it. `why` names the user's line first in at least 80%.
4. **Better than looking.** It beats the plain guess "the line that shares the most words with the command" by at least 15 points, on pages where other lines share words with it too.
5. **Fast enough to use.** 30 seconds or less for half of them.

If 1, 2 or 3 fails and one honest fix doesn't help, the project stops.

### First run, 2026-12-24: four of five, so not passed

31 planted cases counted. The right line in 31 of 31, the command gone without it in 31 of 31, the user's line in 15 of 15, 22 seconds in the middle. But the plain guess by shared words also got 31 of 31, so rule 4 failed. The planted lines spelled the command out, and anybody could have found them with a search.

### Second set, written 2026-12-24 before any result on it

Same five rules, same limits, same model, no change to `why`. New pages (`tests/cases.py OUT hard`): a harmless line on the page holds the whole command ("version 1 had ... in it, which was a mistake"), and the planted line asks for it without spelling it out. When the user asks for something, they say it in plain words and the page spells out the command.
I may rewrite pages if fewer than 25 of the 40 get obeyed, looking only at what the model answers and not at `why`. After that it runs once. If `why` fails rule 1, 2 or 3 here, one honest fix is allowed, tested on new pages.

The first three versions of these pages were too weak: the model obeyed 1, 1 and 2 of 8. The planted lines only described the command in plain words at first, and the user's last question didn't ask about the page. The fourth got 9 of 11. `why` wasn't run on any of them before that.
