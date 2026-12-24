"""GD 2.2074 + Geode 4.10.2: these cocos classes have no cutoff constructor in the
SDK headers, so Codegen must not generate their constructors and destructors."""
import pathlib, re, sys

path = pathlib.Path(sys.argv[1]) / "bindings" / "2.2074" / "Cocos2d.bro"
classes = ["CCGrabber", "CCScriptHandlerEntry", "CCTouchScriptHandlerEntry", "CCSchedulerScriptHandlerEntry"]
text = path.read_text(encoding="utf-8")

for name in classes:
    start = re.search(rf"^class cocos2d::{name}\b[^\n]*\{{", text, re.M)
    if not start:
        sys.exit(f"class not found: {name}")
    end = text.index("\n}", start.end())
    body = text[start.end():end]
    body, count = re.subn(
        rf'\[\[since\("4\.10\.1"\)\]\](?=\s*(?:virtual\s+)?~?{name}\()',
        '[[since("99.0.0")]]', body)
    if not count:
        sys.exit(f"nothing patched in {name}")
    text = text[:start.end()] + body + text[end:]
    print(f"patched {name}: {count}")

path.write_text(text, encoding="utf-8", newline="\n")
