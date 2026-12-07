#!/usr/bin/env python3
"""Repository rules, checked instead of written down.

    tests/lint.py            (or: make lint)
    LINT_BASE=<commit> tests/lint.py   checks the commit messages after that commit
                                        (default: after origin/main, or else the last commit)

Each check prints one line per problem and the script exits 1 if there were any.
"""
import os, re, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
problems = []


def read(path):
    with open(os.path.join(ROOT, path), encoding="utf-8") as f:
        return f.read()


def tracked(*patterns):
    out = subprocess.run(["git", "ls-files", "--", *patterns], cwd=ROOT, capture_output=True, text=True, check=True)
    return out.stdout.split()


def problem(where, what):
    problems.append(f"{where}: {what}")


# 1. Commits are Erik's alone: no AI co-author lines, footers or session links.
ATTRIBUTION = re.compile(r"co-authored-by:.*(claude|anthropic|copilot|cursor)|generated (with|by) \[?(claude|copilot|cursor)|claude\.ai/code", re.I)
def has(ref):
    return subprocess.run(["git", "rev-parse", "-q", "--verify", ref], cwd=ROOT, capture_output=True).returncode == 0


base = os.environ.get("LINT_BASE") or next((r for r in ("origin/main", "HEAD~1") if has(r)), None)
if base:
    log = subprocess.run(["git", "log", "--format=%H%x00%B%x01", f"{base}..HEAD"], cwd=ROOT, capture_output=True, text=True, check=True).stdout
    for entry in filter(None, (e.strip() for e in log.split("\x01"))):
        sha, msg = entry.split("\x00", 1)
        if ATTRIBUTION.search(msg):
            problem(f"commit {sha[:8]}", "AI attribution in the message; commits carry no co-author or footer lines")

# 2. CI runs only on GitHub's free standard runners: no self-hosted runner on a public repo, no paid larger runners.
FREE_RUNNER = re.compile(r"(ubuntu|windows)-(latest|\d+\.\d+)(-arm)?|macos-(latest|\d+)")
for wf in tracked(".github/workflows/*.yml", ".github/workflows/*.yaml"):
    for n, line in enumerate(read(wf).splitlines(), 1):
        for m in re.finditer(r"\b(?:runs-on|os):\s*([^\s,}#]+)", line):
            label = m.group(1).strip("'\"")
            if label.startswith("${{"):
                continue
            if not FREE_RUNNER.fullmatch(label):
                problem(f"{wf}:{n}", f"runner '{label}' isn't a free GitHub-hosted runner")

# 3. Public text: no amateur radio callsigns (South African prefixes) anywhere in the repository.
CALLSIGN = re.compile(r"\bZ[RSTU][0-9][A-Z]{1,3}\b")
for path in tracked("*.md", "*.c", "*.h", "*.js", "*.html", "*.css", "*.sh", "*.yml", "Makefile"):
    for n, line in enumerate(read(path).splitlines(), 1):
        if CALLSIGN.search(line):
            problem(f"{path}:{n}", "looks like a callsign; keep licence details out of the public repo")

# 4. Writing: plain and specific. No em dashes, no brochure words.
BROCHURE = re.compile(r"\b(seamless(ly)?|leverag(e|es|ing)|robust|effortless(ly)?|unlock(s|ing)?|empower(s|ing)?|delve|cutting-edge|game-chang(er|ing)|elevate|supercharge|blazing(ly)?|harness(es|ing)?)\b", re.I)
for path in tracked("*.md", "web/*.html", "web/*.js"):
    for n, line in enumerate(read(path).splitlines(), 1):
        if "—" in line:
            problem(f"{path}:{n}", "em dash; use a comma, colon or a new sentence")
        m = BROCHURE.search(line)
        if m:
            problem(f"{path}:{n}", f"'{m.group(0)}' reads like marketing copy; say what it does")

# 5. The docs match the code.
# 5a. Every remote API route is in docs/REMOTE.md's table, and every documented route exists.
remote_c, web_c, remote_md = read("src/remote.c"), read("src/web.c"), read("docs/REMOTE.md")
code_routes = {"/api/remote/" + r for r in re.findall(r'strcmp\(p, "([^"]+)"\)', remote_c)} | {"/api/alerts"}
doc_routes = set(re.findall(r"^\| (?:GET|POST) \| `([^`]+)`", remote_md, re.M))
for r in sorted(code_routes - doc_routes):
    problem("docs/REMOTE.md", f"{r} is served by src/remote.c but not in the API table")
for r in sorted(doc_routes - code_routes):
    problem("docs/REMOTE.md", f"{r} is in the API table but src/remote.c doesn't serve it")
for r in sorted(set(re.findall(r"`(/api/[a-z-]+)`", remote_md)) - code_routes):
    if f'"{r}"' not in web_c:
        problem("docs/REMOTE.md", f"{r} is mentioned but neither src/remote.c nor src/web.c serves it")

# 5b. Command line options in docs/GUIDE.md are the ones main.c takes.
main_c, guide = read("src/main.c"), read("docs/GUIDE.md")
code_opts = set(re.search(r'getopt\(argc, argv, "([^"]+)"\)', main_c).group(1).replace(":", "")) - {"h"}
doc_opts = set(re.findall(r"^\| `-([A-Za-z])", guide, re.M))
for o in sorted(code_opts - doc_opts):
    problem("docs/GUIDE.md", f"-{o} is an option in src/main.c but not in the Command line table")
for o in sorted(doc_opts - code_opts):
    problem("docs/GUIDE.md", f"-{o} is in the Command line table but src/main.c doesn't take it")

# 5c. Environment variables the docs mention exist in the code.
code_env = set()
for path in tracked("src/*.c", "transcriber/*.c"):
    code_env |= set(re.findall(r'getenv\("([A-Z_]+)"\)', read(path)))
for path in tracked("*.md"):
    for var in sorted(set(re.findall(r"\b(WG_[A-Z_]+|WGT_[A-Z_]+|WAVEGLASS_[A-Z_]+)\b", read(path)))):
        if var not in code_env:
            problem(path, f"{var} is documented but no code reads it")

# 6. Hardware limits learned the hard way.
# A Raspberry Pi 4 transcribing on all four cores restarted every time (research log, 2026-12-03),
# so the station gives whisper at most 3 threads on a Pi. WG_WHISPER_THREADS still overrides it per station.
if "is_raspberry_pi() ? (cores > 3 ? 3 :" not in read("src/clips.c"):
    problem("src/clips.c", "whisper's default on a Raspberry Pi must stay at 3 threads or fewer (a Pi 4 on 4 cores restarts); "
            "use WG_WHISPER_THREADS on one station instead, or update this check if transcribe() was restructured")

for p in problems:
    print(p)
if problems:
    print(f"{len(problems)} problem(s).")
    sys.exit(1)
print("All repository rules hold.")
