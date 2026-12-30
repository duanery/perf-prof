#!/usr/bin/env python3

from PerfProf import PerfProf
from conftest import result_check

import os
import shutil
import subprocess
import tempfile
import pytest

# Standalone BPF binaries: make M=dir TOOL=1, not event sources.
pytestmark = pytest.mark.skipif(not PerfProf.btf_exists(), reason="no /sys/kernel/btf/vmlinux")

SRCTREE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOL_SRC = os.path.join(SRCTREE, 'tests', 'bpf-tool')

def make_tool(directory, *args):
    return subprocess.run(['make', '-C', SRCTREE, 'M=' + directory, 'TOOL=1'] + list(args),
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          universal_newlines=True)

def copy_tool(dest):
    os.mkdir(dest, 0o755)
    for f in ('wakeup.bpf.c', 'wakeup.c'):
        shutil.copy(os.path.join(TOOL_SRC, f), dest)

def test_tool_build_install_clean():
    top = tempfile.mkdtemp(prefix='perf_prof_bpf_tool_')
    try:
        tool = os.path.join(top, 'tool')
        copy_tool(tool)

        r = make_tool(tool)
        assert r.returncode == 0, r.stdout
        binary = os.path.join(tool, 'wakeup')
        assert os.path.isfile(binary)
        assert not os.path.exists(os.path.join(tool, 'wakeup.event.so'))

        ldd = subprocess.run(['ldd', binary], stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, universal_newlines=True)
        assert ldd.returncode == 0, ldd.stdout
        assert 'libbpf.so' not in ldd.stdout

        r = make_tool(tool, 'install', 'DESTDIR=' + top)
        assert r.returncode == 0, r.stdout
        installed = os.path.join(top, 'usr/local/bin/wakeup')
        assert os.path.isfile(installed)

        r = make_tool(tool, 'clean', 'DESTDIR=' + top)
        assert r.returncode == 0, r.stdout
        assert not os.path.exists(binary)
        assert os.path.isfile(installed)

        r = make_tool(tool, 'uninstall', 'DESTDIR=' + top)
        assert r.returncode == 0, r.stdout
        assert not os.path.exists(installed)
        assert os.path.isdir(os.path.join(top, 'usr/local/bin'))
    finally:
        shutil.rmtree(top)

def test_tool_needs_userspace():
    top = tempfile.mkdtemp(prefix='perf_prof_bpf_tool_')
    try:
        tool = os.path.join(top, 'tool')
        os.mkdir(tool, 0o755)
        shutil.copy(os.path.join(TOOL_SRC, 'wakeup.bpf.c'), tool)
        r = make_tool(tool)
        assert r.returncode != 0
        assert 'wakeup.c' in r.stdout
        assert 'main()' in r.stdout
    finally:
        shutil.rmtree(top)

def test_tool_runs():
    top = tempfile.mkdtemp(prefix='perf_prof_bpf_tool_')
    try:
        tool = os.path.join(top, 'tool')
        copy_tool(tool)
        r = make_tool(tool)
        assert r.returncode == 0, r.stdout
        run = subprocess.run([os.path.join(tool, 'wakeup')],
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                             universal_newlines=True)
        assert run.returncode == 0, run.stdout
        assert run.stdout.startswith('count ')
        assert int(run.stdout.split()[1]) > 0
    finally:
        shutil.rmtree(top)

def test_tool_from_devel_tree():
    top = tempfile.mkdtemp(prefix='perf_prof_bpf_tool_')
    try:
        r = subprocess.run(['make', '-C', SRCTREE, 'devel-install',
                            'DESTDIR=' + top, 'DEVEL_DIR=/build'],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           universal_newlines=True)
        assert r.returncode == 0, r.stdout
        build = top + '/build'
        assert os.path.isfile(build + '/lib/bpf/libbpf.a')
        tool = os.path.join(top, 'tool')
        copy_tool(tool)
        r = subprocess.run(['make', '-C', build, 'M=' + tool, 'TOOL=1'],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           universal_newlines=True)
        assert r.returncode == 0, r.stdout
        assert SRCTREE not in r.stdout
        binary = os.path.join(tool, 'wakeup')
        assert os.path.isfile(binary)
        deps = set()
        for f in os.listdir(tool):
            if not f.endswith('.cmd'):
                continue
            with open(os.path.join(tool, f)) as cmd:
                for line in cmd:
                    for tok in line.split():
                        if tok.startswith(SRCTREE):
                            deps.add(tok.rstrip('\\'))
        assert not deps, deps
        ldd = subprocess.run(['ldd', binary], stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, universal_newlines=True)
        assert 'libbpf.so' not in ldd.stdout
    finally:
        shutil.rmtree(top)
