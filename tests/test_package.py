#!/usr/bin/env python3
"""Build the message console from the committed Git package without a provider."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--builder', default='nilbuild', help='package-aware nilbuild executable')
    args = parser.parse_args()
    builder = shutil.which(args.builder)
    if not builder:
        parser.error('nilbuild not found, set --builder to its path')
    revision = subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=ROOT, text=True).strip()
    with tempfile.TemporaryDirectory(prefix='webview package ') as folder:
        root = Path(folder)
        project = root / 'consumer'
        project.mkdir()
        # Copy only the application. Its in-tree project has a direct import path.
        shutil.copyfile(ROOT / 'examples/message-console/src/main.matrix', project / 'main.matrix')
        (project / 'nil.project.nildata').write_text(f'''nildata 1
object
  schema is "nil.project.v1"
  name is "nilwebview-message-console"
  entry is "main.matrix"
  dependencies is an array
    item is an object
      name is "nilwebview"
      git is "{ROOT.as_uri()}"
      commit is "{revision}"
    end object
  end array
end object
''', encoding='utf-8')
        environment = dict(os.environ, NIL_PACKAGE_CACHE=str(root / 'cache'))

        def build(*args):
            subprocess.run([str(Path(builder).resolve()), *args], cwd=project,
                           env=environment, check=True, timeout=180)

        build('fetch')
        lock = project / 'nil.lock.nildata'
        original = lock.read_text(encoding='utf-8')
        if f'commit is "{revision}"' not in original or 'sha256:' not in original:
            raise AssertionError('the lock must identify the package commit and content')
        build('build', '--target', 'all', '--locked')
        if lock.read_text(encoding='utf-8') != original:
            raise AssertionError('the locked build changed the package lock')
        print('Message console built for VM and native with locked nilwebview', revision)


if __name__ == '__main__':
    main()
