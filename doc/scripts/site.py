#!/usr/bin/env python3
"""Make the web site (GitHub Pages) out of the built HTML.

    python3 -I scripts/site.py TARGET [REF]      (from doc/, after make)

TARGET must not exist or be empty. REF is the commit that the links into the
source name (default: main). Give a commit: the links carry line numbers, and
those stay right only when the source under them does not change.

It fails when a link leads nowhere: a page, an anchor, a source file, or a name
that the source does not have.
"""

import os
import re
import shutil
import sys

SRC = 'https://github.com/vrtql/websockets/blob/'
CODE = re.compile(r'href="' + re.escape(SRC) + r'main/src/([\w./]+)#(\w+)"')
LINK = re.compile(r'(?:href|src)="([^"]*)"')


def fail(text):
    sys.exit('site: ' + text)


def line_of(name, path):
    """The line that declares a name: at the left margin, not in a comment"""
    if not os.path.exists(path):
        return None
    text = open(path, encoding='utf-8').read()
    text = re.sub(r'/\*.*?\*/|//[^\n]*',
                  lambda m: re.sub(r'[^\n]', ' ', m.group()), text, flags=re.S)
    word = re.escape(name)
    for pattern in (r'^[A-Za-z][^\n;=]*?\b%s\s*\(' % word,        # function
                    r'^typedef (?:struct|enum) %s\b' % word,      # named type
                    r'^\}\s*%s;' % word,                          # unnamed type
                    r'^extern [^\n]*\b%s;' % word):               # variable
        found = re.search(pattern, text, re.M)
        if found:
            return text.count('\n', 0, found.start()) + 1
    return None


def main():
    if len(sys.argv) not in (2, 3):
        fail('usage: scripts/site.py TARGET [REF]')
    target, ref = sys.argv[1], (sys.argv + ['main'])[2]
    if not os.path.exists('html/ws.html'):
        fail('run make first, and run this from doc/')
    if os.path.exists(target) and os.listdir(target):
        fail(target + ' is not empty')
    os.makedirs(target, exist_ok=True)

    finds, pages = [], {}
    for f in sorted(os.listdir('html')):
        if not f.endswith('.html'):
            shutil.copyfile('html/' + f, os.path.join(target, f))
            continue
        text = open('html/' + f, encoding='utf-8').read()

        def code(m):
            line = line_of(m.group(2), '../src/' + m.group(1))
            if line is None:
                finds.append('%s: no %s in src/%s' % (f, m.group(2), m.group(1)))
            return 'href="%s%s/src/%s#L%s"' % (SRC, ref, m.group(1), line)

        text = CODE.sub(code, text)
        # The first page of a site is index.html
        text = re.sub(r'href="ws\.html(?=["#])', 'href="index.html', text)
        pages['index.html' if f == 'ws.html' else f] = text

    for f, text in pages.items():
        for link in LINK.findall(text):
            if re.match(r'https?:|mailto:', link):
                continue
            page, _, anchor = link.partition('#')
            if page and page not in pages:
                if not os.path.exists(os.path.join(target, page)):
                    finds.append('%s: no page %s' % (f, link))
            elif anchor and not re.search(r'(?:name|id)="%s"' % re.escape(anchor),
                                          pages[page or f]):
                finds.append('%s: no anchor %s' % (f, link))
        with open(os.path.join(target, f), 'w', encoding='utf-8') as out:
            out.write(text)

    # Tells GitHub to take the files as they are
    open(os.path.join(target, '.nojekyll'), 'w').close()
    if finds:
        print('\n'.join(finds))
        fail('%d dead links' % len(finds))
    print('%d pages in %s' % (len(pages), target))


main()
