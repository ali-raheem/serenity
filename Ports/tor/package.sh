#!/usr/bin/env -S bash ../.port_include.sh
port='tor'
version='0.4.9.18'
useconfigure='true'
use_fresh_config_sub='true'
files=(
    "https://dist.torproject.org/tor-${version}.tar.gz#d40321e3b9fadd8783e2c9d1606586592f2c65184b1c6e81d1fbe3fd586cdc59"
)
depends=(
    'libevent'
    'openssl'
    'zlib'
)
configopts=(
    "--with-libevent-dir=${SERENITY_INSTALL_ROOT}/usr/local"
    "--with-openssl-dir=${SERENITY_INSTALL_ROOT}/usr/local"
    "--with-zlib-dir=${SERENITY_INSTALL_ROOT}/usr/local"
    '--disable-asciidoc'
    '--disable-manpage'
    '--disable-html-manual'
    '--disable-lzma'
    '--disable-zstd'
    '--disable-seccomp'
    '--disable-systemd'
    '--disable-libscrypt'
    '--disable-tool-name-check'
    '--disable-gcc-hardening'
    '--disable-linker-hardening'
    '--enable-pic'
    '--localstatedir=/var'
    '--sysconfdir=/etc'
    # SerenityOS's glob() is an unimplemented stub that crashes, so let Tor
    # fall back to its non-wildcard %include handling.
    'ac_cv_func_glob=no'
)
