#
# Copyright 2020 New Relic Corporation. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
#

#
# ARGs passed from GHA workflow.
#

ARG PHP_VER

FROM php:${PHP_VER:-8.5}-trixie AS php-gnu-libpcre

ARG PCRE_VERSION=10.49
ARG PCRE_SHA256="53c156e1ba416a20da8e65395daa132da0d80e76910424caca3fcdae7831d384 *pcre2-${PCRE_VERSION}.tar.bz2"
ARG PCRE_SOURCE="https://github.com/PCRE2Project/pcre2/releases/download/pcre2-${PCRE_VERSION}/pcre2-${PCRE_VERSION}.tar.bz2"
ARG PCRE_BUILD_ROOT="/build"
ARG PCRE_SOURCE_DIR="$PCRE_BUILD_ROOT/src"
ARG PCRE_BUILD_DIR="$PCRE_BUILD_ROOT/build"
ARG PCRE_INSTALL_ROOT="/usr/local"
ARG PCRE_TARGET_FILE=pcre2-${PCRE_VERSION}.tar.bz2

# filesystem layout for libpcre build
# /build/src                       location for downloaded and extracted source code
# /build/src/pcre-${PCRE_VERSION}  extraacted source code

# provision to be able to build libpcre
RUN export DEBIAN_FRONTEND=noninteractive && \
 apt-get update && \
 apt-get install -y --no-install-recommends \
 # build essentials:
 build-essential \
 # tools required to download source package:
 curl openssl

# grab PCRE source
WORKDIR ${PCRE_SOURCE_DIR}
RUN curl -L -f -o $PCRE_TARGET_FILE "$PCRE_SOURCE" || { echo "pcre download failed" >&2; exit 1; }

# verify source
RUN openssl dgst -sha256 -r $PCRE_TARGET_FILE > /tmp/pcre-sha256 && \
  echo "${PCRE_SHA256}" >> /tmp/dist-sha256 && \
  cmp -s /tmp/pcre-sha256 /tmp/dist-sha256 || { echo "sha256 for pcre source failed!" >&2; exit 1; }

# extract
RUN mkdir $PCRE_BUILD_DIR && bzip2 -dc "$PCRE_TARGET_FILE" | tar -C $PCRE_BUILD_DIR -xf-

# configure pcre
WORKDIR $PCRE_BUILD_DIR/pcre2-${PCRE_VERSION}
RUN ./configure \
      --prefix=$PCRE_INSTALL_ROOT \
      --disable-dependency-tracking \
      --disable-jit \
      --enable-shared \
      --enable-static \
      --enable-unicode \
      --enable-newline-is-anycrlf \
      --with-pic \
      CFLAGS='-fPIC -DPIC' \
      CXXFLAGS='-fPIC -DPIC'

#build libpcre
RUN make -j || return 1

# install libpcre
# interesting artifacts to copy to other images
# /usr/local/lib/libpcre*                     libpcre shared and static libraries
# /usr/local/lib/pkgconfig/libpcre*           libpcre pkgconfig files
# /usr/local/include/pcre*                    libpcre include files
RUN make install || return 1

FROM php:8.6-trixie

RUN docker-php-source extract

ARG DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
# Install build entrypoint - make:
    make \
# Makefile's default shell:
    bash \
# git; techincally not needed to build agent but is required for successfull
# processing of top level Makefile:
# - make/version.mk if GIT_COMMIT is not defined, git is used to compute it:
    git \
# The following are required to build PHP extension:
    $PHPIZE_DEPS \
# valgrind, awk; required for agent-valgrind and axiom-valgrind targets
    valgrind gawk \
# Other useful developer tools:
    vim lcov gdb strace ccache procps psmisc curl wget bzip2 zip unzip perl sqlite3 openssl \
# Other build dependencies:
    automake \
    autotools-dev \
    dnsutils \
    gyp \
    insserv \
    libc6 libc6-dev libc6-dbg \
    libcurl4-openssl-dev \
    libedit-dev \
    libgtest-dev \
    libmcrypt-dev \
    libonig-dev \
# 8T protobuf code in axiom depends on libprotobuf-c library
    libprotobuf-c-dev \
    libreadline-dev \
    libssl-dev \
    libsqlite3-dev \
    libtool \
    libxml2 libxml2-dev \
    locales \
    locales-all \
    netcat-openbsd \
# needed to generate 8T protobuf code in daemon
    protobuf-compiler \
# needed to generate 8T protobuf code in axiom
    protobuf-c-compiler \
    python3-yaml \
    ${PHP_USER_SPECIFIED_PACKAGES} \
    zlib1g-dev

# pgsql extension
RUN apt-get install -y --no-install-recommends libpq-dev
RUN docker-php-ext-install pgsql

# install latest go to work with the daemon
COPY --from=golang:1.27.5 /usr/local/go /usr/local/go
ENV PATH /usr/local/go/bin:$PATH

# copy libpcre from php-gnu-libpcre layer
# PCRE library is needed by axiom/util_regex
COPY --from=php-gnu-libpcre /usr/local/lib /usr/local/lib/
COPY --from=php-gnu-libpcre /usr/local/include /usr/local/include/
ENV PCRE_STATIC=yes
COPY --from=ghcr.io/php/pie:bin /pie /usr/bin/pie

#
# If the debian version is buster, don't install python-dev-is-python3
#
RUN if [ -z "$(grep '^10\.' /etc/debian_version)" ]; then \
    apt-get install -y  --no-install-recommends python-dev-is-python3; \
    fi

#
# argon2 is required to build PHP
#
RUN if [ -n "$(grep '^13\.' /etc/debian_version)" ]; then \
    apt-get install -y --no-install-recommends libargon2-dev; \
    else \
    apt-get install -y --no-install-recommends argon2 libghc-argon2-dev; \
    fi

# install composer
COPY --from=composer ["/usr/bin/composer", "/usr/bin/composer"]

#
# The explain plan in the sql tests contain partition/filtered properties
# but the tests can't currently be updated  to reflect that since the sql
# database on our CI doesn't include those values.
#
# Further explanation:
#   mysql tests are written to work with mysql 5.6 (or earlier?) server
#   mysql server 5.7+ have additional columns (as mentioned above) which
#   will cause the current mysql tests to fail.
#
# arm64 notes:
#   mysql server 8.0 is currently the only version available for arm64
#   and 8.0 has problems with how the explanation for informational_schema
#   work (refer to bug https://bugs.mysql.com/bug.php?id=102536) so to run
#   the mysql tests a separate machine running mysql server 5.6 is required.
RUN docker-php-ext-install mysqli pdo pdo_mysql pdo_pgsql mbstring

# install redis extension required by test_redis:
RUN \
  php_cmp=$(php -r "echo version_compare(PHP_VERSION, '8.6.0', '>=');"); \
  if [ "$php_cmp" = 1 ]; then \
    # pecl is deprecated and no longer ships in 8.6 docker images
    pie install -n phpredis/phpredis:@dev; \
  else \
    php_cmp=$(php -r "echo version_compare(PHP_VERSION, '7.4.0', '>=');"); \
    if [ "$php_cmp" = 1 ]; then \
      # install latest redis for PHPs >= 7.4
      echo 'no' | pecl install redis; \
    else \
      # install redis-4.3.0 - last one with support for php 7.2
      echo 'no' | pecl install redis-4.3.0; \
    fi \
  fi && docker-php-ext-enable redis

# memcache
# Pre 8.0 requires 4.0.5.2
RUN \
  php_cmp=$(php -r "echo version_compare(PHP_VERSION, '8.5.0', '>=');"); \
  if [ "$php_cmp" = 1 ]; then \
  # pecl install memcache && docker-php-ext-enable memcache; \
    echo "memcache unsupported for PHP 8.5+"; \
  else \
    php_cmp=$(php -r "echo version_compare(PHP_VERSION, '8.0.0', '>');"); \
    if [ "$php_cmp" = 1 ]; then \
      pecl install memcache && docker-php-ext-enable memcache; \
    else \
      pecl install memcache-4.0.5.2 && docker-php-ext-enable memcache; \
    fi \
  fi

# memcached
RUN apt-get install -y --no-install-recommends libmemcached-dev
RUN \
  php_cmp=$(php -r "echo version_compare(PHP_VERSION, '8.6.0', '>=');"); \
  if [ "$php_cmp" = 1 ]; then \
    # pecl is deprecated and no longer ships in 8.6 docker images
    pie install -n php-memcached/php-memcached:@dev; \
  else \
    pecl install memcached; \
  fi && docker-php-ext-enable memcached

# uopz
# Pre-8.0 requires 6.1.2
# uopz incompatible with JIT on PHP 8.0+
RUN \
  php_cmp=$(php -r "echo version_compare(PHP_VERSION, '8.0.0', '<');"); \
  if [ "$php_cmp" = 1 ]; then \
    pecl install uopz-6.1.2 && docker-php-ext-enable uopz; \
    # configure uopz to honor exit() and die() otherwise it just ignores these
    echo "uopz.exit=1" > /usr/local/etc/php/conf.d/uopz-enable-exit.ini; \
  fi

# install predis
# installation will be in /usr/src/vendor/predis/predis
# which is value which should be used for PREDIS_HOME
WORKDIR /usr/src
RUN composer require "predis/predis"
RUN composer update

#
# These args need to be repeated so we can propagate the VARS within this build context.
#
ARG PHP_VER
ENV PHP_VER=${PHP_VER}
ARG PS1
ENV PS1="New Relic > "

ARG USER=developer
ARG UID=501
ARG GID=20
RUN useradd --uid ${UID} --gid ${GID} --shell /bin/bash --create-home ${USER}
USER ${USER}
# QOL aliases
# `rebuild` - make clean + make agent + make tests
# `integ` - run all integration tests
RUN echo 'alias integ="/usr/src/myapp/bin/integration_runner -agent /usr/src/myapp/agent/.libs/newrelic.so"' >> ~/.bashrc \
  && echo 'alias rebuild="make -C agent clean && rm agent/Makefile && make && make tests"' >> ~/.bashrc
WORKDIR /usr/src/myapp
# Avoid "fatal: detected dubious ownership in repository at '/usr/src/myapp/'" error
# when running git commands inside container with host volume mounted:
RUN git config --global --add safe.directory /usr/src/myapp/
CMD ["bash"]
