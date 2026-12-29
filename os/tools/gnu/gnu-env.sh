# /usr/share/devios/gnu-env.sh -- package dev-gnu (docs/devtools.md); /etc/profile reads it when it is there.
# Build systems (cmake, meson, ./configure, make's built-in rules) take Alpine's gcc and g++, not DeviOS's own
# cc and c++, and ./configure reads /usr/share/devios/config.site.  A value you set yourself stays.
if [ -x /usr/bin/gcc ]; then
    export CC="${CC:-gcc}"
    export CXX="${CXX:-g++}"
    export CONFIG_SITE="${CONFIG_SITE:-/usr/share/devios/config.site}"
fi
