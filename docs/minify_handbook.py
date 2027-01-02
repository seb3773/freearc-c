#!/usr/bin/env python3
"""Minify docs/freearc-c-handbook*.html into self-extracting LZ0 HTML files.

Zero external dependencies (Python 3 stdlib + sibling MIT docs/lz0.py from
https://github.com/seb3773/lz0). Preserves <pre>, <code>, <textarea>, and JS
string/template/regex semantics verbatim. Validates the minified payload (all
CLS rows, balanced HTML tags, `node --check` on inner scripts, and exact JS
LZ0 SHA-256 round-trip when `node` is available). Pass `--plain` to skip LZ0.
"""

import base64
import glob
import gzip
import os
import re
import secrets
import subprocess
import sys
import tempfile


def minify_css(css: str) -> str:
    # Protect quoted strings FIRST so /* ... */ inside content:"a/*b*/" is never stripped
    strs = []
    nonce = f"CSSSTR{secrets.token_hex(6)}"

    def stash_str(m):
        idx = len(strs)
        strs.append(m.group(0))
        return f"\x00{nonce}_{idx}\x00"

    css = re.sub(r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'', stash_str, css)
    # Remove /* ... */ comments safely outside strings
    css = re.sub(r"/\*.*?\*/", "", css, flags=re.S)
    # Collapse whitespace
    css = re.sub(r"\s+", " ", css)
    # Tighten around punctuation (do not drop space before ':' so descendant `a :hover` stays intact)
    css = re.sub(r"\s*([{};,>~])\s*", r"\1", css)
    css = re.sub(r":\s+", ":", css)
    # Remove unnecessary trailing semicolon before closing brace
    css = css.replace(";}", "}")
    for idx in range(len(strs) - 1, -1, -1):
        css = css.replace(f"\x00{nonce}_{idx}\x00", strs[idx])
    return css.strip()


def minify_js(js: str) -> str:
    """Safe lexer-based JS minifier (strips comments & excess whitespace)."""
    out = []
    i = 0
    n = len(js)
    prev_sig = ""  # last non-whitespace emitted char

    # Track whether '/' starts a regex literal
    def can_start_regex(ch: str, last_word: str) -> bool:
        if not ch:
            return True
        if ch in "(=,[!&|?:;{}\n+-*%^~<>":
            return True
        if last_word in ("return", "case", "throw", "typeof", "void", "delete", "in", "of", "new", "yield", "await"):
            return True
        return False

    last_word = ""
    had_newline = False

    while i < n:
        c = js[i]

        # Line comment
        if c == "/" and i + 1 < n and js[i + 1] == "/":
            i += 2
            while i < n and js[i] != "\n":
                i += 1
            continue

        # Block comment
        if c == "/" and i + 1 < n and js[i + 1] == "*":
            i += 2
            while i + 1 < n and not (js[i] == "*" and js[i + 1] == "/"):
                if js[i] == "\n":
                    had_newline = True
                i += 1
            i += 2
            continue

        # Strings & template literals
        if c in ("'", '"', "`"):
            quote = c
            if had_newline and out and out[-1] not in ("\n", ";", "{", "}", ","):
                out.append("\n")
            had_newline = False
            start = i
            i += 1
            while i < n:
                ch = js[i]
                if ch == "\\":
                    i += 2
                    continue
                if ch == quote:
                    i += 1
                    break
                i += 1
            out.append(js[start:i])
            prev_sig = quote
            last_word = ""
            continue

        # Regex literal
        if c == "/" and can_start_regex(prev_sig, last_word):
            if had_newline and out and out[-1] not in ("\n", ";", "{", "}", ","):
                out.append("\n")
            had_newline = False
            start = i
            i += 1
            in_class = False
            while i < n:
                ch = js[i]
                if ch == "\\":
                    i += 2
                    continue
                if ch == "[":
                    in_class = True
                elif ch == "]":
                    in_class = False
                elif ch == "/" and not in_class:
                    i += 1
                    while i < n and js[i].isalpha():
                        i += 1
                    break
                i += 1
            out.append(js[start:i])
            prev_sig = "/"
            last_word = ""
            continue

        # Whitespace
        if c.isspace():
            if c == "\n":
                had_newline = True
            i += 1
            continue

        # Identifier / number word
        if c.isalnum() or c in "_$":
            start = i
            while i < n and (js[i].isalnum() or js[i] in "_$"):
                i += 1
            word = js[start:i]
            if out:
                last_out = out[-1]
                if had_newline and prev_sig not in ("", "{", "}", ";", ",", "(", "[", "?", ":", "=", "+", "-", "*", "/", "&", "|", "!"):
                    out.append("\n")
                elif last_out and (last_out[-1].isalnum() or last_out[-1] in "_$`'\""):
                    out.append(" ")
            had_newline = False
            out.append(word)
            prev_sig = word[-1]
            last_word = word
            continue

        # Multi-character operators (keep intact, e.g. ++, --, ===, &&, ||, =>)
        if i + 2 < n and js[i:i + 3] in ("===", "!==", "...", ">>>"):
            if had_newline and prev_sig not in ("", "{", "}", ";", ",", "(", "[", "=", ":", "?"):
                out.append("\n")
            had_newline = False
            tok = js[i:i + 3]
            out.append(tok)
            prev_sig = tok[-1]
            last_word = ""
            i += 3
            continue
        if i + 1 < n and js[i:i + 2] in ("++", "--", "==", "!=", "<=", ">=", "=>", "&&", "||", "??", "?.", "+=", "-=", "*=", "/=", "<<", ">>", "**"):
            tok = js[i:i + 2]
            if tok in ("++", "--") and had_newline and out and prev_sig not in ("", "{", "}", ";", ",", "(", "[", "=", ":", "?", "&&", "||"):
                # Preserve ASI boundary (e.g. `a\n++b` must not become `a++b`)
                out.append("\n")
            elif tok in ("++", "--") and out and out[-1].endswith(tok[0]):
                out.append(" ")
            elif had_newline and tok not in ("++", "--") and prev_sig not in ("", "{", "}", ";", ",", "(", "[", "=", ":", "?"):
                out.append("\n")
            had_newline = False
            out.append(tok)
            prev_sig = tok[-1]
            last_word = ""
            i += 2
            continue

        # Punctuation / single-char operators
        if had_newline and c in ("(", "[", "`", "+", "-", "/"):
            if out and prev_sig not in ("", "{", "}", ";", ",", "(", "[", "=", ":", "?", "&&", "||"):
                out.append("\n")
        elif out and c in ("+", "-") and out[-1].endswith(c):
            out.append(" ")
        had_newline = False
        out.append(c)
        prev_sig = c
        last_word = ""
        i += 1

    return "".join(out).strip()


def minify_html(html: str) -> str:
    # Protect <style>, <script>, <pre>, <code>, <textarea> with collision-free sentinel
    tokens = []
    nonce = f"PH{secrets.token_hex(8)}"
    while nonce in html:
        nonce = f"PH{secrets.token_hex(8)}"

    def stash(m):
        open_tag, tag, body, close_tag = m.group(1), m.group(2).lower(), m.group(3), m.group(4)
        if tag == "style":
            body = minify_css(body)
        elif tag == "script":
            body = minify_js(body)
        idx = len(tokens)
        tokens.append(f"{open_tag}{body}{close_tag}")
        return f"\x00{nonce}_{idx}\x00"

    pattern = re.compile(
        r"(<(style|script|pre|code|textarea)\b[^>]*>)(.*?)(</\2\s*>)",
        flags=re.S | re.I,
    )

    work = pattern.sub(stash, html)
    # Remove HTML comments (preserve conditional comments if any)
    work = re.sub(r"<!--(?!\[if).*?-->", "", work, flags=re.S)
    # Collapse runs of whitespace
    work = re.sub(r"[ \t\r\n]+", " ", work)
    # Remove whitespace adjacent to block/structural tags only (preserves inline & SVG text spacing)
    block = (
        r"(?:html|head|body|title|meta|link|style|script|header|footer|nav|main|"
        r"section|article|aside|div|figure|figcaption|h[1-6]|p|ul|ol|li|dl|dt|dd|"
        r"table|thead|tbody|tfoot|tr|th|td|details|summary|pre|blockquote|hr|br|"
        r"form|fieldset|legend|select|option|svg|rect|circle|path|line|polygon)"
    )
    work = re.sub(rf"(</?{block}\b[^>]*>)\s+", r"\1", work, flags=re.I)
    work = re.sub(rf"\s+(</?{block}\b[^>]*>)", r"\1", work, flags=re.I)
    # Trim edges
    work = work.strip()

    # Restore protected blocks (in reverse order in case of nested <code> inside <pre>)
    for idx in range(len(tokens) - 1, -1, -1):
        work = work.replace(f"\x00{nonce}_{idx}\x00", tokens[idx])
    return work + "\n"


def validate(html: str, repo_root: str) -> tuple:
    rows = re.findall(r'<tr\s+class="cls-row"[^>]*>\s*<td><code>([^<]+)</code>', html)
    dirs = sorted(os.path.basename(d) for d in glob.glob(os.path.join(repo_root, "cls/cls-*")) if os.path.isdir(d))
    if len(rows) != len(dirs) or set(rows) != set(dirs):
        raise RuntimeError(f"CLS catalog mismatch: html={len(rows)} dirs={len(dirs)}")

    fpm_rows = re.findall(r'<td><code>(fpm-[^<]+)</code>', html)
    fpm_dirs = sorted(os.path.basename(d) for d in glob.glob(os.path.join(repo_root, "fpm/fpm-*")) if os.path.isdir(d))
    if len(fpm_rows) != len(fpm_dirs) or set(fpm_rows) != set(fpm_dirs):
        raise RuntimeError(f"FPM catalog mismatch: html={len(fpm_rows)} dirs={len(fpm_dirs)}")

    scripts = re.findall(r"<script[^>]*>(.*?)</script>", html, flags=re.S)
    js_checked = False
    for i, sc in enumerate(scripts):
        with tempfile.NamedTemporaryFile("w", suffix=".js", delete=False, encoding="utf-8") as f:
            f.write(sc)
            tf = f.name
        try:
            r = subprocess.run(["node", "--check", tf], capture_output=True, text=True)
            js_checked = True
        except FileNotFoundError:
            r = None
        finally:
            os.unlink(tf)
        if r is not None and r.returncode != 0:
            raise RuntimeError(f"JS syntax error in script[{i}]: {r.stderr.strip()}")

    void = {"meta", "link", "br", "hr", "img", "input", "source", "area", "base", "col", "embed", "param", "track", "wbr", "path", "circle", "rect", "line", "polyline", "polygon", "stop"}
    cleaned = re.sub(r"<!--.*?-->", "", html, flags=re.S)
    cleaned = re.sub(r"<script[^>]*>.*?</script>", "<script></script>", cleaned, flags=re.S)
    cleaned = re.sub(r"<style[^>]*>.*?</style>", "<style></style>", cleaned, flags=re.S)
    stack = []
    for m in re.finditer(r"<(/?)([a-zA-Z][a-zA-Z0-9-]*)(?:\s[^>]*)?(/?)>", cleaned):
        closing, tag, selfclose = m.group(1), m.group(2).lower(), m.group(3)
        if tag in void or selfclose:
            continue
        if not closing:
            stack.append(tag)
        else:
            if not stack or stack[-1] != tag:
                raise RuntimeError(f"HTML mismatch </{tag}> top={stack[-1] if stack else None}")
            stack.pop()
    if stack:
        raise RuntimeError(f"Unclosed HTML tags: {stack[-10:]}")
    return len(rows), len(dirs), ("OK" if js_checked else "SKIPPED (node not found)")


LZ0_BOOT_JS = (
    '(()=>{try{'
    'const r=atob(document.getElementById("z").textContent),n=r.length,s=new Uint8Array(n);'
    'for(let i=0;i<n;i++)s[i]=r.charCodeAt(i);'
    'if(s.length<8||s[0]!==76||s[1]!==90||s[2]!==48||s[3]!==49)throw 1;'
    'const z=(s[4]|s[5]<<8|s[6]<<16|s[7]<<24)>>>0,o=new Uint8Array(z);'
    'let p=8,q=0,t=0,l=1;'
    'const b=()=>{const c=t,h=c<<1&255;if(h){t=h;return c>>>7}if(p>=s.length)throw 3;const v=s[p++];t=(v<<1|1)&255;return v>>>7},'
    'g=k=>{let v=1;while(!b())v=v<<1|b()^k;return v},'
    'w=(d,m)=>{for(let i=0;i<m;i++)o[q+i]=o[q-d+i];q+=m};'
    'if(z)L:for(;;){let m=g(0);if(m>z-q||p+m>s.length)throw 4;o.set(s.subarray(p,p+m),q);p+=m;q+=m;if(!b()){w(l,g(0));if(!b())continue}'
    'for(;;){if(!b())break L;if(p>=s.length)throw 5;l=g(1)*256-s[p++];const x=b()<<2|b()<<1|b();w(l,x<7?x+2:8+g(0));if(!b())break}}'
    'if(q!==z)throw 2;'
    'const h=new TextDecoder().decode(o);'
    'document.open();document.write(h);document.close();'
    'if(location.hash)setTimeout(()=>{const e=document.getElementById(location.hash.slice(1));if(e)e.scrollIntoView()},0)'
    '}catch(e){document.body.textContent="LZ0 decompress error: "+e}})();'
)


def wrap_lz0(minified: str, script_dir: str, src_name: str) -> tuple:
    """Compress minified HTML with LZ0 level 9 and wrap in a self-extracting HTML shell."""
    if script_dir not in sys.path:
        sys.path.insert(0, script_dir)
    import lz0

    raw_b = minified.encode("utf-8")
    comp = lz0.encode(raw_b, level=9)
    if lz0.decode(comp) != raw_b:
        raise RuntimeError("LZ0 Python round-trip verification failed")

    lang_m = re.search(r'<html\b[^>]*\blang="([^"]+)"', minified, flags=re.I)
    title_m = re.search(r"<title>(.*?)</title>", minified, flags=re.S | re.I)
    lang = lang_m.group(1) if lang_m else "en"
    title = title_m.group(1) if title_m else "The FreeArc-c Handbook"
    if lang.lower().startswith("ru"):
        noscript = f"Включите JavaScript для распаковки этого LZ0-руководства или откройте {src_name}."
    elif lang.lower().startswith("fr"):
        noscript = f"Activez JavaScript pour décompresser ce guide LZ0, ou ouvrez {src_name}."
    else:
        noscript = f"Enable JavaScript to decompress this LZ0 handbook, or open {src_name}."

    b64 = base64.b64encode(comp).decode("ascii")
    wrapped = (
        f'<!DOCTYPE html><html lang="{lang}"><head><meta charset="utf-8">'
        '<meta name="viewport" content="width=device-width,initial-scale=1">'
        f"<title>{title}</title></head><body>"
        f"<noscript>{noscript}</noscript>"
        f'<script type="text/plain" id="z">{b64}</script>'
        f"<script>{LZ0_BOOT_JS}</script>"
        "</body></html>\n"
    )

    lz0_js_status = "SKIPPED (node not found)"
    verify_js = (
        "const fs=require('fs'),c=require('crypto');"
        "const h=fs.readFileSync(process.argv[1],'utf8');"
        "const e=fs.readFileSync(process.argv[2]);"
        "const b=h.match(/id=\"z\">([^<]+)<\\/script>/)[1];"
        "const j=h.match(/<\\/script><script>(.*)<\\/script>/s)[1];"
        "let w=null;"
        "const d={getElementById:i=>i==='z'?{textContent:b}:null,open(){},write(s){w=s},close(){},body:{textContent:''}};"
        "new Function('document','location','setTimeout',j)(d,{hash:''},()=>{});"
        "if(d.body.textContent)throw new Error(d.body.textContent);"
        "const g=Buffer.from(w,'utf8');"
        "const h1=c.createHash('sha256').update(e).digest('hex');"
        "const h2=c.createHash('sha256').update(g).digest('hex');"
        "if(h1!==h2)throw new Error('SHA mismatch '+h1+' != '+h2);"
    )
    with tempfile.NamedTemporaryFile("w", suffix=".html", delete=False, encoding="utf-8") as fw, \
         tempfile.NamedTemporaryFile("wb", suffix=".html", delete=False) as fe:
        fw.write(wrapped)
        fe.write(raw_b)
        tw, te = fw.name, fe.name
    try:
        r = subprocess.run(["node", "-e", verify_js, tw, te], capture_output=True, text=True)
        if r.returncode != 0:
            raise RuntimeError(f"LZ0 JS round-trip failed: {r.stderr.strip()}")
        lz0_js_status = "OK"
    except FileNotFoundError:
        pass
    finally:
        os.unlink(tw)
        os.unlink(te)

    return wrapped, len(comp), lz0_js_status


def main() -> int:
    script_dir = os.path.dirname(os.path.abspath(__file__))
    repo_root = os.path.dirname(script_dir)
    args = sys.argv[1:]
    check_only = False
    use_lz0 = True
    if "--check" in args:
        check_only = True
        args = [a for a in args if a != "--check"]
    if "--plain" in args:
        use_lz0 = False
        args = [a for a in args if a != "--plain"]

    src = args[0] if len(args) > 0 else os.path.join(script_dir, "freearc-c-handbook.html")
    dst = args[1] if len(args) > 1 else os.path.join(script_dir, "freearc-c-handbook.lz0.html" if use_lz0 else "freearc-c-handbook.min.html")

    raw = open(src, "r", encoding="utf-8").read()
    minified = minify_html(raw)
    n_rows, n_dirs, js_status = validate(minified, repo_root)

    if use_lz0:
        out_html, lz0_raw_b, lz0_status = wrap_lz0(minified, script_dir, os.path.basename(src))
        extra = f", LZ0 JS SHA-256 {lz0_status}"
    else:
        out_html, lz0_raw_b, extra = minified, 0, ""

    if check_only:
        existing = open(dst, "r", encoding="utf-8").read() if os.path.isfile(dst) else ""
        if existing != out_html:
            print(f"OUT OF DATE: {dst} does not match generated output from {src} (run `make handbook`)", file=sys.stderr)
            return 1
        print(f"UP TO DATE: {dst} ({n_rows}/{n_dirs} CLS rows, HTML balanced, JS syntax {js_status}{extra})")
        return 0

    with open(dst, "w", encoding="utf-8") as f:
        f.write(out_html)

    raw_b = len(raw.encode("utf-8"))
    min_b = len(minified.encode("utf-8"))
    out_b = len(out_html.encode("utf-8"))
    pct = 100.0 * (1.0 - out_b / raw_b)
    print(f"Source  : {src} ({raw_b:,} B)")
    print(f"Minified: {min_b:,} B")
    if use_lz0:
        print(f"LZ0 raw : {lz0_raw_b:,} B ({100.0 * lz0_raw_b / min_b:.1f}% of minified)")
        print(f"Output  : {dst} ({out_b:,} B, -{pct:.1f}% vs source, -{100.0 * (1.0 - out_b / min_b):.1f}% vs minified)")
    else:
        gz_b = len(gzip.compress(minified.encode("utf-8"), compresslevel=9))
        print(f"Output  : {dst} ({out_b:,} B, -{pct:.1f}%), gzip -9: {gz_b:,} B")
    print(f"Checks  : {n_rows}/{n_dirs} CLS rows, HTML balanced, JS syntax {js_status}{extra}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
