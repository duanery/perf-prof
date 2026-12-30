%define standalone %{?python_tarball:1}%{!?python_tarball:0}

%if %{standalone}
%define release 1.virt
%else
%define release 1%{?dist}
%endif

%define LIB_DIR /usr/lib64/%{name}
%define TRACEEVENT_DIR %{LIB_DIR}/traceevent
%define PLUGINS_DIR %{TRACEEVENT_DIR}/plugins
%define TOOLS_DIR /usr/share/%{name}/tools
%define DEVEL_DIR %{LIB_DIR}/build
%define has_btf %(test -f /sys/kernel/btf/vmlinux && echo 1 || echo 0)
%define has_tcmalloc %(test -f /usr/include/gperftools/tcmalloc.h && echo 1 || echo 0)

# The BPF event ABI (src/bpf_event.h, BPF_EVENT_ABI), provided as the
# bpf-event-abi capability for external rpm packages to require. Read from the
# source tree when building in one, else from the release tarball.
%global bpf_event_abi %( { cat src/bpf_event.h ../src/bpf_event.h %{_builddir}/perf-prof-%{version}/src/bpf_event.h 2>/dev/null || tar -xzOf %{_sourcedir}/%{tag}.tar.gz --wildcards '*/src/bpf_event.h' 2>/dev/null; } | awk '/^#define[[:space:]]+BPF_EVENT_ABI[[:space:]]+[0-9]+/{print $3; exit}')
%if %{has_btf}
%if 0%{?bpf_event_abi} == 0
%error cannot read BPF_EVENT_ABI from src/bpf_event.h: set tag or build from the source tree
%endif
%endif

%undefine _disable_source_fetch
%define debug_package %{nil}

%if %{standalone}
%define PYTHON_DIR %{LIB_DIR}/python
# python-build-standalone is built with LLVM, use llvm-strip to handle its binaries correctly
%global __strip /usr/bin/llvm-strip
# Use standalone python3 to byte-compile .py files instead of system python
%global __brp_python_bytecompile %{_rpmconfigdir}/brp-python-bytecompile "%{_builddir}/python/bin/python3" 0 1
# Skip shebang mangling for the bundled python stdlib and the perf-prof tools:
# the tools use `#!/usr/bin/env -S perf-prof python ...` shebangs, which
# brp-mangle-shebangs would corrupt (it strips `env`, leaving `-S` as the interpreter).
%global __brp_mangle_shebangs_exclude_from (%{PYTHON_DIR}|%{TOOLS_DIR})
%else
# Skip shebang mangling for the perf-prof tools (env -S shebang would be corrupted).
%global __brp_mangle_shebangs_exclude_from %{TOOLS_DIR}
%endif


Name:           perf-prof
Version:        %{version}
Release:        %{release}
License:        GPL2
Group:          Unspecified
Summary:        Profiling based on perf_event
Distribution:   OpenCloudOS
Vendor:         Tencent
URL:            https://github.com/OpenCloudOS
BuildArch:      x86_64 aarch64
ExclusiveArch:  x86_64 aarch64

Requires:       elfutils-libelf
Requires:       glibc
Requires:       xz-libs
Requires:       libunwind
%if %{has_tcmalloc}
Requires:       gperftools-libs
%endif
%if ! %{standalone}
Requires:       python3-libs
%endif

BuildRequires:  elfutils-libelf-devel
BuildRequires:  xz-devel
BuildRequires:  libunwind-devel
%if %{standalone}
BuildRequires:  patchelf, llvm
%else
BuildRequires:  python3-devel
%endif
%if %{has_btf}
BuildRequires:  llvm, clang
BuildRequires:  bpftool
Provides:       bpf-event-abi = %{bpf_event_abi}
%endif

# source files
# Use {tag} which is auto-detected by rpm.sh to support both old (1.5.5) and new (v1.6.0) tag formats
Source:         https://github.com/OpenCloudOS/perf-prof/archive/refs/tags/%{tag}.tar.gz
%if %{standalone}
Source1:        %{python_tarball}
%endif
Patch0: glibc_2.17.patch

%description
Kernel profiler based on perf_event and ebpf

%if %{has_btf}
%package devel
Summary:        Build tree of the external BPF event modules of perf-prof
Requires:       %{name} = %{version}-%{release}
Requires:       make, gcc, clang, llvm, bpftool, kernel-headers
Requires:       elfutils-libelf-devel, zlib-devel

%description devel
What building a BPF event module (bpf:xxx, loaded by perf-prof from
%{LIB_DIR}/bpf-events and $PERF_PROF_BPF_EVENT_PATH) or a standalone BPF binary
takes, without the source of perf-prof, as kernel-devel is for the modules of
the kernel:

    make -C %{DEVEL_DIR} M=$PWD          # $PWD/xxx.bpf.c -> $PWD/xxx.event.so
    make -C %{DEVEL_DIR} M=$PWD install  # and into %{LIB_DIR}/bpf-events
    make -C %{DEVEL_DIR} M=$PWD TOOL=1   # $PWD/xxx.bpf.c + xxx.c -> $PWD/xxx
    make -C %{DEVEL_DIR} M=$PWD TOOL=1 install  # and into /usr/local/bin

See the example in %{_docdir}/%{name}-devel/examples. Install it at the version
of perf-prof: a module built for another BPF event ABI is refused.
%endif

%prep
# GitHub strips 'v' prefix from directory name: v1.6.0 -> perf-prof-1.6.0
%setup -q -n %{name}-%{version}
%if %{defined glibc_217}
%patch0 -p1
%endif
%if %{standalone}
# Extract python-build-standalone into BUILD directory
rm -rf %{_builddir}/python
tar xzf %{SOURCE1} -C %{_builddir}
%endif

%build
%if %{standalone}
make PYTHON=%{_builddir}/python/bin/python3 PYTHON_HOME=%{PYTHON_DIR}
%else
make
%endif
strip -g %{name}

%install
rm -rf %{buildroot}
# The binary with flamegraph.pl and trace2heatmap.pl, the traceevent plugins,
# the directory the BPF event modules (*.event.so, make M=dir install) are
# loaded from, the standalone tools (tools/), the bash completion and the user
# guide (build/Makefile.install). The tools keep the executable bits from git:
# analysis scripts are 0755 with a `#!/usr/bin/env -S perf-prof python ...`
# shebang (exempted from brp-mangle-shebangs above), while modules loaded by
# those scripts (e.g. func_latency.py, imported by func_latency.sh from the
# same dir) are 0644.
%if %{standalone}
make PYTHON=%{_builddir}/python/bin/python3 PYTHON_HOME=%{PYTHON_DIR} install DESTDIR=%{buildroot}
%else
make install DESTDIR=%{buildroot}
%endif

%if %{has_btf}
# The build tree of the BPF event modules and standalone binaries: the rules
# (the Makefile of this tree), the headers of libbpf and of perf-prof a
# module may use, and libbpf.a for a standalone binary to link.
%if %{standalone}
make PYTHON=%{_builddir}/python/bin/python3 PYTHON_HOME=%{PYTHON_DIR} devel-install DESTDIR=%{buildroot} DEVEL_DIR=%{DEVEL_DIR}
%else
make devel-install DESTDIR=%{buildroot} DEVEL_DIR=%{DEVEL_DIR}
%endif
mkdir -p %{buildroot}%{_docdir}/%{name}-devel/examples
cp tests/bpf-event/ext_switch.bpf.c tests/bpf-event/ext_switch.c tests/bpf-event/ext_switch.h \
   %{buildroot}%{_docdir}/%{name}-devel/examples/
%endif

%if %{standalone}
# Install python-build-standalone runtime
mkdir -p %{buildroot}%{PYTHON_DIR}
cp -a %{_builddir}/python/* %{buildroot}%{PYTHON_DIR}/
# Remove unnecessary files to reduce package size
rm -rf %{buildroot}%{PYTHON_DIR}/include
find %{buildroot}%{PYTHON_DIR} -name '__pycache__' -type d -exec rm -rf {} + 2>/dev/null || true
find %{buildroot}%{PYTHON_DIR} -name '*.pyc' -delete 2>/dev/null || true

# Fix rpath to point to installed python lib directory
patchelf --set-rpath %{PYTHON_DIR}/lib %{buildroot}/usr/bin/%{name}
%endif

%files
/usr/bin/%{name}
/usr/bin/flamegraph.pl
/usr/bin/trace2heatmap.pl
%{PLUGINS_DIR}
%dir %{LIB_DIR}/bpf-events
%{TOOLS_DIR}
%if %{standalone}
%{PYTHON_DIR}
%endif
/etc/bash_completion.d/%{name}
/usr/share/doc/%{name}

%if %{has_btf}
%files devel
%{DEVEL_DIR}
%{_docdir}/%{name}-devel
%endif


%changelog
