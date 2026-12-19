# Copyright (c) 2026 Serialcomms (GitHub).
#
# SPDX-License-Identifier: BSD-3-Clause

"""Usage: tools/docs_to_wiki.py OUT [SRC]

Turn the docs in SRC (default: this repository) into wiki pages in OUT:
page names without .md, links between converted pages kept as wiki links,
images copied beside the pages, every other relative link pointed at the
file on GitHub. The H1 is dropped: the wiki shows the page name as the
title. Pages without a contents list get one, built from their ##
headings. .github/workflows/wiki.yml runs this and pushes OUT to the
wiki."""
import os, re, shutil, sys

SRC = sys.argv[2] if len(sys.argv) > 2 else os.path.join(os.path.dirname(__file__), "..")
REPO = os.environ.get("GITHUB_REPOSITORY", "Serialcomms/lib_pico_usb_rc1")
BLOB = f"https://github.com/{REPO}/blob/main/"
OUT = sys.argv[1]
FENCE = re.compile(r"^\s*(```|~~~)")
LINK = re.compile(r"(!?)\[([^\]]*)\]\(([^)\s]+)\)")
IMAGE_TYPES = (".png", ".jpg", ".jpeg", ".gif", ".svg")
WIKI_LINK = re.compile(r"\]\(https://github\.com/[^)]*/wiki/?\)")

# (group, [(source, page)]): the order here is the sidebar's order
GROUPS = [
    ("lib_pico_usb", [
        ("docs/USING.md", "Using"),
        ("docs/EXAMPLES.md", "Examples"),
        ("docs/DESIGN.md", "Design"),
        ("docs/TIMING.md", "Timing"),
        ("docs/TESTING.md", "Testing"),
        ("docs/NCM_SPEC.md", "NCM-Spec"),
        ("docs/MSC_SCSI.md", "MSC-SCSI"),
        ("docs/USB_HUBS.md", "USB-Hubs"),
        ("docs/GLOSSARY.md", "Glossary"),
    ]),
    ("Host setup", [
        ("docs/HOST_SETUP.md", "Host-Setup"),
        ("docs/HOST_WINDOWS.md", "Host-Windows"),
        ("docs/HOST_LINUX.md", "Host-Linux"),
        ("docs/HOST_MACOS.md", "Host-macOS"),
        ("docs/HOST_SERVER_ACCESS.md", "Host-Server-Access"),
    ]),
    ("lib_pico_ipv4", [
        ("lib_pico_ipv4/README.md", "IPv4"),
        ("lib_pico_ipv4/docs/README.md", "IPv4-Documents"),
        ("lib_pico_ipv4/docs/DESIGN.md", "IPv4-Design"),
        ("lib_pico_ipv4/docs/RFCS.md", "IPv4-RFCs"),
        ("lib_pico_ipv4/docs/DHCP_CONFORMANCE.md", "IPv4-DHCP-Conformance"),
        ("lib_pico_ipv4/docs/SNTP_CONFORMANCE.md", "IPv4-SNTP-Conformance"),
        ("lib_pico_ipv4/docs/LWIP_COMPARISON.md", "IPv4-lwIP-Comparison"),
        ("lib_pico_ipv4/docs/GLOSSARY.md", "IPv4-Glossary"),
    ]),
]
HOME = ("README.md", "Home")
PAGES = dict([HOME] + [entry for _, entries in GROUPS for entry in entries])
FOOTER = ["Home", "Using", "Examples", "Design", "Timing", "Host-Setup", "Glossary", "IPv4"]


def title(page):
    return page.replace("-", " ")


def copy_image(dest):
    name = os.path.basename(dest)
    shutil.copyfile(os.path.join(SRC, dest), os.path.join(OUT, name))
    return name


def relink(match, here):
    bang, text, target = match.groups()
    if re.match(r"^(https?:|mailto:|#)", target):
        return match.group(0)
    path, _, frag = target.partition("#")
    dest = os.path.normpath(os.path.join(os.path.dirname(here), path))
    if dest in PAGES:
        new = PAGES[dest]
    elif dest.lower().endswith(IMAGE_TYPES) and os.path.exists(os.path.join(SRC, dest)):
        new = copy_image(dest)
    else:
        new = BLOB + dest
    return f"{bang}[{text}]({new}{'#' + frag if frag else ''})"


def drop_wiki_pointer(text):
    """Remove the paragraph that points readers at the wiki: on the wiki
    itself it would link to its own pages"""
    paragraphs = text.split("\n\n")
    return "\n\n".join(p for p in paragraphs if not WIKI_LINK.search(p))


def convert(here):
    out, in_fence, dropped_h1 = [], False, False
    source = drop_wiki_pointer(open(os.path.join(SRC, here)).read())
    for line in source.split("\n"):
        if FENCE.match(line):
            in_fence = not in_fence
        if not in_fence:
            if not dropped_h1 and line.startswith("# "):
                dropped_h1 = True
                continue
            line = LINK.sub(lambda m: relink(m, here), line)
        out.append(line)
    return "\n".join(out).lstrip("\n")


def sections(here):
    """(title, anchor) for each ## heading, as GitHub makes anchors"""
    found, in_fence = [], False
    for line in open(os.path.join(SRC, here)):
        if FENCE.match(line):
            in_fence = not in_fence
        elif not in_fence and line.startswith("## "):
            heading = line[3:].strip()
            anchor = re.sub(r"[^\w\- ]", "", heading.lower()).replace(" ", "-")
            found.append((heading, anchor))
    return found


def contents(here):
    """A numbered list of the page's ## sections, for pages without one"""
    found = sections(here)
    if len(found) < 2:
        return ""
    items = [f"{n}. [{t}](#{a})" for n, (t, a) in enumerate(found, 1)]
    return "Contents:\n\n" + "\n".join(items) + "\n\n"


def write_page(here, page):
    text = convert(here)
    if "\nContents:\n" not in "\n" + text:
        text = contents(here) + text
    open(os.path.join(OUT, f"{page}.md"), "w").write(text)


def write_sidebar():
    side = ["**[Home](Home)**", ""]
    for group, entries in GROUPS:
        side.append(f"**{group}**")
        side += [f"* [{title(page)}]({page})" for _, page in entries]
        side.append("")
    open(os.path.join(OUT, "_Sidebar.md"), "w").write("\n".join(side))


def write_footer():
    links = [f"[{title(page)}]({page})" for page in FOOTER]
    open(os.path.join(OUT, "_Footer.md"), "w").write(" · ".join(links) + "\n")


def clear_output():
    for name in os.listdir(OUT):
        if name.endswith(".md") or name.lower().endswith(IMAGE_TYPES):
            os.remove(os.path.join(OUT, name))


def main():
    os.makedirs(OUT, exist_ok=True)
    clear_output()
    for here, page in PAGES.items():
        write_page(here, page)
    write_sidebar()
    write_footer()


main()
