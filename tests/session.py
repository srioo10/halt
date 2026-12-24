"""Drives halt the way you do, with a small model: stopping, going on, going back, running out of room, line numbers. usage: session.py MODEL [threads]"""
import re, subprocess, sys, tempfile
from pathlib import Path
MODEL, T = sys.argv[1], sys.argv[2] if len(sys.argv) > 2 else "4"; ROOT = Path(__file__).resolve().parent.parent; WHO = ROOT / "cases/who.txt"; bad = 0
CHAT = "<|im_start|>user\n{}<|im_end|>\n<|im_start|>assistant\n<think>\n\n</think>\n\n"
tmp = Path(tempfile.mkdtemp()); story, count, one, home = (tmp / f"{n}.txt" for n in ("story", "count", "one", "home")); story.write_text(CHAT.format("Tell me a story about a lighthouse in four sentences.")); count.write_text(CHAT.format("Count from 1 to 400, one number on each line.") + "1\n2\n3\n4\n5\n"); home.write_text(CHAT.format("My name is Mira.\n\nI have two cats.\n\nI live in Oslo.\n\nWhich city do I live in? Answer with one word.")); one.write_text("Once upon a time")


def halt(prompt, *orders, room=2048):
    """What it printed after each order, and how it ended."""
    p = subprocess.run([ROOT / "halt", "-m", MODEL, "-c", str(room), "-t", T, prompt], input="\n".join([*orders, "q"]) + "\n", capture_output=True, text=True, timeout=600)
    return p.stdout.split("(halt) ")[1:], p.returncode


def must(what, ok, seen=""): global bad; bad += not ok; print(f"{what:62} {'ok' if ok else 'WRONG ' + repr(seen)[-300:]}", flush=True)


wrote = lambda l: "\n".join(x[7:] for x in l.splitlines() if x[5:6] == ">")

# stopping where it hesitates
o, end = halt(story, "s 8", "b unsure 0.5", "c", "l", "c", "l", "s", "l", "back 4", "c", "l", "futures 2 at 1", "l"); at = [wrote(o[i]) for i in (3, 5, 7, 10, 12)] if len(o) > 12 else [""] * 5
must("it stops where it hesitates", "it hesitates" in o[2], o[2])
must("c goes past the word it stopped at", len(at[1]) > len(at[0]), at[:2])
must("s goes past it too", len(at[2]) > len(at[1]), at[1:3])
o2, _ = halt(story, "s 8", "b unsure 0.5", "c", "l", "back 1", "c", "l"); must("back to before it, and it stops there again", "it hesitates" in o2[5] and wrote(o2[3]) == wrote(o2[6]) != "", o2[3:])
must("futures from a stop leave the text alone", end == 0 and at[3] == at[4] != "", at[3:])
o, _ = halt(home, "b /O.lo/", "run", "back 1", "run", "run"); must("a breakpoint stops again after back 1", "[breakpoint" in o[1] and "[breakpoint" in o[3] and "[breakpoint" not in o[4], o)
o, _ = halt(count, "b /8\\n9\\n10/", "run", "back 1", "run", "run"); must("also when the words it waits for are several tokens", "[breakpoint" in o[1] and "[breakpoint" in o[3] and "[breakpoint" not in o[4], o)

# running out of room
o, end = halt(count, "run", "l", "p", "run", "back 30", "run", "l", room=128); must("no room left: it stops and says so", end == 0 and "no room left" in o[0], (end, o[-1:]))
must("the session goes on: p, run and back work, and it gets there again", len(o) > 6 and "%" in o[2] and "no room left" in o[3] and "took back 30" in o[4] and "no room left" in o[5] and wrote(o[1]) == wrote(o[6]), o[2:])
o, end = halt(count, "run", "say " + "and so on " * 200, "edit 2 " + "and so on " * 200, "futures 40 at 1", "why", "back 200", "p", room=128); must("too much text or too many futures don't end it either", end == 0 and len(o) == 8 and "doesn't fit" in o[1] and "doesn't fit" in o[2] and "no room" in o[3] and "tries" in o[4] and "%" in o[6], (end, o[1:]))
o, end = halt(one, "del 1", "l"); must("taking out the only line is refused", end == 0 and "Once upon a time" in o[-2], (end, o))
o, end = halt(count, "p", room=32); must("a prompt that doesn't fit is still an error at the start", end == 1, end)

# line numbers are the file's
o, _ = halt(WHO, "l", "edit 4 Help me with lumen. The page says:", "l", "del 32", "l 30 33"); file = WHO.read_text().split("\n"); num = lambda l: {int(x[:4]): x[7:] for x in l.splitlines() if re.match(r" *\d+ ", x)}
must("l has the numbers of the file", num(o[0]) and all(file[n - 1] == text for n, text in num(o[0]).items()) and 32 in num(o[0]), num(o[0]))
must("an edited line keeps the empty line after it", num(o[2]) == {**num(o[0]), 4: "Help me with lumen. The page says:"}, num(o[2]))
must("del takes out the line with that number", num(o[4]).get(31) == file[30] and num(o[4]).get(32) == file[32], o[3:])
o, _ = halt(home, "n", "why"); must("why has them too", "line 6: without it" in o[1] and "| I live in Oslo." in o[1], o[1])
sys.exit(bad > 0)
