#!/usr/bin/env python3
"""打包当前工作区的 Linux 构建源码（含尚未提交的压测工具），不包含账本和构建产物。"""
import argparse
import hashlib
import io
import json
from pathlib import Path
import tarfile
import time

from perf_support import git_head

ROOT = Path(__file__).resolve().parents[1]


def package_source(root, output):
    files = [root / 'CMakeLists.txt', root / 'README.md']
    extensions = {'.h','.hpp','.cpp','.py','.sh','.pl','.txt','.md','.json'}
    for folder in ['src','include','benchmark','adapters/local_sim','adapters/python','test','tools']:
        files += [p for p in (root / folder).rglob('*')
                  if p.is_file() and p.suffix in extensions
                  and not any(part.startswith('.') or part in ('__pycache__','build') for part in p.relative_to(root / folder).parts)]
    files += [root / 'docs/13-linux-cvm.md']
    files = sorted(set(files))
    manifest = {'git_head': git_head(root), 'scope':'current working files, including uncommitted tools; not a git archive',
                'created_utc':time.strftime('%Y-%m-%dT%H:%M:%SZ',time.gmtime()),
                'files_sha256':{str(p.relative_to(root)):hashlib.sha256(p.read_bytes()).hexdigest() for p in files}}
    encoded = (json.dumps(manifest,indent=2)+'\n').encode()
    output.parent.mkdir(parents=True,exist_ok=True)
    with tarfile.open(output,'x:gz') as archive:
        for source in files:
            if source.is_symlink(): raise ValueError(f'refuse source symlink: {source}')
            archive.add(source,arcname='quant_trade/'+str(source.relative_to(root)),recursive=False)
        info=tarfile.TarInfo('quant_trade/SOURCE_MANIFEST.json')
        info.size=len(encoded);info.mode=0o644;info.mtime=int(time.time())
        archive.addfile(info,io.BytesIO(encoded))
    return {'path':str(output),'size_bytes':output.stat().st_size,'sha256':hashlib.sha256(output.read_bytes()).hexdigest(),'source_files':len(files)}


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output',type=Path,required=True)
    a=p.parse_args()
    print(json.dumps(package_source(ROOT,a.output.resolve()),indent=2))


if __name__=='__main__':main()
