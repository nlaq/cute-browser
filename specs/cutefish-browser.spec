Name:           cutefish-browser
Version:        0.5.4
Release:        1%{?dist}
Summary:        Lightweight sandboxed browser: one process per window, strict and calls modes
License:        BSD-3-Clause
# Replace with the browser's repository once it has one.
URL:            https://github.com/cutefishos/cutefish-webkit
# Build the tarball with ./make-tarball.sh (it prefixes files with %%{name}-%%{version}/).
Source0:        %{name}-%{version}.tar.gz

ExclusiveArch:  x86_64 aarch64

BuildRequires:  cmake >= 3.20
BuildRequires:  gcc-c++
BuildRequires:  make
BuildRequires:  pkgconfig
BuildRequires:  desktop-file-utils
BuildRequires:  libcurl-devel
# The engine (built from cutefish-webkit.spec in the same COPR project).
BuildRequires:  pkgconfig(cutefish-webkit)
BuildRequires:  cutefish-webkit-devel >= 2.54.2
# The UI toolkit: ADJUST to the real package name that ships its headers
# (ui/*.h, base/*.h) and library.
BuildRequires:  cutefish-toolkit-devel
# bubblewrap is a hard dependency: build time (its path is baked into the
# binary) and run time (the browser refuses to open a window without it).
BuildRequires:  bubblewrap >= 0.3.1
BuildRequires:  xdg-dbus-proxy

Requires:       cutefish-webkit%{?_isa} >= 2.54.2
Requires:       bubblewrap >= 0.3.1
Requires:       xdg-dbus-proxy
# Calls windows: hardware decode, PipeWire capture, portals.
Recommends:     gstreamer1-plugins-bad-free
Recommends:     pipewire
Recommends:     xdg-desktop-portal
Recommends:     libva-utils

%description
Cutefish Browser opens every window in its own process with a non-persistent
data store. Strict windows (the default) have no WebRTC, camera, microphone or
WebGL; "calls" windows enable them only for an allow-list of domains (Jitsi,
Zoom, Meet, Teams, ... plus your own) and prompt for every capture request.
Web content only runs inside cutefish-webkit's bubblewrap sandbox, verified at
start-up and while running; without bubblewrap the browser shows an error and
loads nothing.

%prep
%autosetup

%build
%cmake \
    -DCMAKE_BUILD_TYPE=Release \
    -DCUTEFISH_BWRAP_EXECUTABLE=%{_bindir}/bwrap \
    -DCUTEFISH_DBUS_PROXY_EXECUTABLE=%{_bindir}/xdg-dbus-proxy
%cmake_build

%install
%cmake_install
desktop-file-validate %{buildroot}%{_datadir}/applications/cutefish-browser.desktop

%files
%doc PLAN.md
# Add a LICENSE file with your name and list it here: %license LICENSE
%{_bindir}/cutefish-browser
%{_datadir}/applications/cutefish-browser.desktop
%{_datadir}/icons/hicolor/scalable/apps/cutefish-browser.svg
%{_datadir}/cutefish-browser/

%changelog
* Sat Dec 12 2026 Cutefish Browser packaging <packager@example.invalid> - 0.1.0-1
- Initial package.
