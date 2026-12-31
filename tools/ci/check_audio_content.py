#!/usr/bin/env python3
"""The engine's bundled audio content (manual 30, "Default surface content"): engine/audio/content and its fragment content.manifest.json.

Every file of the folder has one entry in the fragment with its sha256, and every entry names a file. Every recording (.ogg, .wav, .flac,
.mp3) carries the CC0 licence and its provenance: the source page, the author, the licence text's address, the day it was fetched and a
download address; its library and entry fields name the source, and the third-party notice (docs/licensing/third-party) names it too. A generated impulse response (manual 30, "Convolution reverb") names
the room description it is made from (generated_from) instead; with --cli <jage> each is made again with `jage audio ir make` and must
be byte for byte the file. No file is in the fragment twice and no text holds an e-mail address.
One line per finding, exit 1; --self-test runs the checks against small trees made in a temporary folder.
"""
import hashlib
import json
import os
import re
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_temp import temp_dir  # noqa: E402

RECORDINGS = ('.ogg', '.wav', '.flac', '.mp3')
CC0 = 'CC0-1.0'
NOTICE = ('docs', 'licensing', 'third-party', 'surface-recordings-CC0-1.0.txt')
CC0_URL = 'https://creativecommons.org/publicdomain/zero/1.0/'
MAIL = re.compile(r'[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}')


def check(folder, cli=None, notice=None):
    findings = []
    noticed = None
    if notice:
        with open(notice, encoding='utf-8') as f:
            noticed = f.read()
    fragment = os.path.join(folder, 'content.manifest.json')
    try:
        with open(fragment, encoding='utf-8') as f:
            text = f.read()
        doc = json.loads(text)
    except (OSError, ValueError) as e:
        return ['%s: %s' % (fragment, e)]
    if MAIL.search(text):
        findings.append('%s holds an e-mail address' % fragment)
    if doc.get('format') != 'jage-audio-content' or doc.get('version') != 1:
        findings.append('%s is not a jage-audio-content fragment of version 1' % fragment)
    entries = {}
    for e in doc.get('files', []):
        path = e.get('path', '')
        if path in entries:
            findings.append('%s appears twice in the fragment' % path)
        entries[path] = e
    on_disk = set()
    for dirpath, _, names in os.walk(folder):
        for name in names:
            rel = os.path.relpath(os.path.join(dirpath, name), folder).replace(os.sep, '/')
            if rel == 'content.manifest.json' or name.startswith('.'):
                continue
            on_disk.add(rel)
    for rel in sorted(on_disk - set(entries)):
        findings.append('%s has no entry in the fragment' % rel)
    for rel in sorted(set(entries) - on_disk):
        findings.append('the fragment names %s, which is not in the folder' % rel)
    for rel in sorted(on_disk & set(entries)):
        e = entries[rel]
        with open(os.path.join(folder, rel), 'rb') as f:
            digest = hashlib.sha256(f.read()).hexdigest()
        if e.get('sha256') != digest:
            findings.append('%s: sha256 %s in the fragment, %s on disk' % (rel, e.get('sha256'), digest))
        if not rel.lower().endswith(RECORDINGS):
            continue
        if e.get('generated_from'):
            room = e['generated_from']
            if room not in entries:
                findings.append('%s: generated from %s, which has no entry in the fragment' % (rel, room))
                continue
            if cli:
                with temp_dir("audio-ir-make") as tmp:
                    made = os.path.join(str(tmp), 'made.wav')
                    r = subprocess.run([cli, 'audio', 'ir', 'make', os.path.join(folder, room), '--out', made], capture_output=True, text=True)
                    if r.returncode != 0:
                        findings.append('%s: jage audio ir make %s failed: %s' % (rel, room, r.stderr.strip()))
                        continue
                    with open(made, 'rb') as f:
                        again = hashlib.sha256(f.read()).hexdigest()
                if again != digest:
                    findings.append('%s is not what its room description %s makes now (%s): make it again with jage audio ir make' % (rel, room, again))
            continue
        if e.get('licence') != CC0:
            findings.append('%s: licence %r, a recording is CC0-1.0 only' % (rel, e.get('licence')))
        src = e.get('source') or {}
        for key in ('source', 'download', 'author', 'licence_url', 'fetched'):
            if not src.get(key):
                findings.append('%s: its provenance has no %s' % (rel, key))
        if src.get('licence') != CC0 or src.get('licence_url') != CC0_URL:
            findings.append('%s: its source does not state CC0-1.0 with %s' % (rel, CC0_URL))
        if src.get('fetched') and not re.fullmatch(r'\d{4}-\d{2}-\d{2}', src['fetched']):
            findings.append('%s: fetched %r is not a day (YYYY-MM-DD)' % (rel, src['fetched']))
        prov = e.get('provenance') or {}
        if not prov.get('library') or prov.get('entry') != src.get('source'):
            findings.append('%s: its manifest provenance does not name the source page' % rel)
        if noticed is not None and (os.path.basename(rel) not in noticed or str(src.get('source')) not in noticed):
            findings.append('%s: the third-party notice %s does not name it with its source page' % (rel, notice))
    return findings


def self_test():
    ok = True
    with temp_dir("audio-content") as folder, temp_dir("audio-notice") as outside:
        tmp = str(folder)
        os.makedirs(os.path.join(tmp, 'audio'))
        clip = os.path.join(tmp, 'audio', 'a.ogg')
        with open(clip, 'wb') as f:
            f.write(b'OggS')
        digest = hashlib.sha256(b'OggS').hexdigest()
        good = {'path': 'audio/a.ogg', 'sha256': digest, 'licence': CC0,
                'provenance': {'library': 'example.org (someone)', 'entry': 'https://example.org/a', 'revision': 'r'},
                'source': {'source': 'https://example.org/a', 'download': 'https://example.org/a.ogg', 'author': 'someone',
                           'licence': CC0, 'licence_url': CC0_URL, 'fetched': '2026-12-18'}}

        notice = os.path.join(str(outside), 'notice.txt')
        with open(notice, 'w', encoding='utf-8') as f:
            f.write('a.ogg https://example.org/a')

        def run(files, expect):
            nonlocal ok
            with open(os.path.join(tmp, 'content.manifest.json'), 'w', encoding='utf-8') as f:
                json.dump({'format': 'jage-audio-content', 'version': 1, 'files': files}, f)
            got = check(tmp, notice=notice)
            if bool(got) != expect:
                ok = False
                print('self-test: expected %s, got %s' % ('findings' if expect else 'none', got))
        run([good], False)
        run([dict(good, licence='CC-BY-4.0')], True)
        run([dict(good, sha256='0' * 64)], True)
        run([], True)
        run([dict(good, source=dict(good['source'], author=''))], True)
        run([good, dict(good, path='audio/b.ogg')], True)
        mp3 = os.path.join(tmp, 'audio', 'c.mp3')
        with open(mp3, 'wb') as f:
            f.write(b'OggS')
        run([good, {'path': 'audio/c.mp3', 'sha256': digest}], True)
        os.remove(mp3)
        with open(notice, 'w', encoding='utf-8') as f:
            f.write('b.ogg https://example.org/b')
        run([good], True)
        with open(notice, 'w', encoding='utf-8') as f:
            f.write('a.ogg https://example.org/a')
        made = os.path.join(tmp, 'audio', 'r.ir.wav')
        with open(made, 'wb') as f:
            f.write(b'RIFF')
        gen = {'path': 'audio/r.ir.wav', 'sha256': hashlib.sha256(b'RIFF').hexdigest(), 'generated_from': 'audio/r.room.json'}
        run([good, gen], True)
        with open(os.path.join(tmp, 'audio', 'r.room.json'), 'w', encoding='utf-8') as f:
            f.write('{}')
        room = {'path': 'audio/r.room.json', 'sha256': hashlib.sha256(b'{}').hexdigest()}
        run([good, gen, room], False)
        os.remove(made)
        os.remove(os.path.join(tmp, 'audio', 'r.room.json'))
    return 0 if ok else 1


def main(argv):
    if len(argv) > 1 and argv[1] == '--self-test':
        return self_test()
    args = argv[1:]
    cli = None
    if '--cli' in args:
        at = args.index('--cli')
        cli = args[at + 1] if at + 1 < len(args) else None
        del args[at:at + 2]
    root = args[0] if args else os.path.join(os.path.dirname(__file__), '..', '..')
    findings = check(os.path.join(root, 'engine', 'audio', 'content'), cli, os.path.join(root, *NOTICE))
    for line in findings:
        print(line)
    return 1 if findings else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
