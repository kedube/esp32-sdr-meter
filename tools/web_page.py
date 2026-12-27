#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Prepare the board's web page for the firmware: web_page.py INDEX.HTML OUT.GZ OUT.H

Compresses the page, and writes the hashes of its scripts for the header that tells
browsers to run nothing else."""
import base64
import gzip
import hashlib
import re
import sys

source, packed, header = sys.argv[1:]
with open(source, "rb") as f:
    page = f.read()
scripts = re.findall(rb"<script>(.*?)</script>", page, re.S)
if not scripts or len(scripts) != page.count(b"<script"):
    sys.exit(f"{source}: every script has to be between <script> and </script>")
hashes = ("'sha256-" + base64.b64encode(hashlib.sha256(s).digest()).decode() + "'" for s in scripts)
with open(packed, "wb") as f:
    f.write(gzip.compress(page, 9, mtime=0))  # the same page always gives the same file
with open(header, "w") as f:
    f.write('/* Made by tools/web_page.py */\n#define PAGE_SCRIPTS "' + " ".join(hashes) + '"\n')
