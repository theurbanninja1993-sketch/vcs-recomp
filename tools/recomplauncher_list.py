#!/usr/bin/env python3
"""Writes a game's achievements as a RecompLauncher list (format 1, "events").

    tools/recomplauncher_list.py games/lcs/achievements.toml > lcs-list.json

The result is what their List Builder takes, and what a player will see there. It is
a draft for a person to look over: nothing here sends anything. The description of a
hidden challenge is replaced, since their format has no hidden flag; --show-hidden
keeps it. Format: github.com/elripalda/RecompAchievements, docs/SPEC.md.
"""
import argparse
import json
import re
import sys

ICONS = {"Story": "flag", "Side": "car", "Collect": "gem", "Stat": "target", "Quirky": "dice", "Capstone": "trophy"}


def read(path):
    head, items, current = {}, [], None
    for line in open(path, encoding="utf-8"):
        line = line.strip()
        if line == "[achievement]":
            current = {}
            items.append(current)
        elif line == "[set]":
            current = head
        elif line and not line.startswith("#") and current is not None:
            key, _, value = line.partition("=")
            current[key.strip()] = value.strip()
    return head, items


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("toml")
    parser.add_argument("--versions", help='port versions the list is for, e.g. ">=0.1.17"')
    parser.add_argument("--show-hidden", action="store_true")
    args = parser.parse_args()
    head, items = read(args.toml)

    story = [a for a in items if a["category"] == "Story"]
    out, problems, events = [], [], set()
    for a in items:
        hidden = a.get("hidden") == "1"
        event = a.get("event", "")
        if not re.fullmatch(r"[a-z0-9-]+", event) or event in events:
            problems.append(f"{a['id']}: the event name {event!r} is missing, odd or used twice")
        events.add(event)
        if int(a["points"]) not in (5, 10, 25, 50):
            problems.append(f"{a['id']}: {a['points']} points; only 5, 10, 25 and 50 exist there")
        entry = {"id": int(a["id"]), "title": a["title"], "description": a["description"], "points": int(a["points"])}
        if hidden and not args.show_hidden:
            entry["description"] = "A hidden challenge in one of the story missions."
        if a["category"] == "Story":
            entry["type"] = "win" if a is story[-1] else "progression"
        elif hidden:
            entry["type"] = "missable"
        entry["event"] = event
        if hidden:
            entry["bonus"] = True  # as in the port: not needed to finish the set
        entry["icon"] = "secret:purple" if hidden else ICONS.get(a["category"], "star")
        out.append(entry)
    if problems:
        sys.exit("\n".join(problems))
    result = {"format": 1, "game": head["launcher_id"], "source": "events", "console": "ps2"}
    if args.versions:
        result["versions"] = args.versions
    result["achievements"] = out
    print(json.dumps(result, indent=2, ensure_ascii=False))


if __name__ == "__main__":
    main()
