# DOCKERFILE
#
# The code in this file is part of Pyxplot
# <http://www.pyxplot.org.uk>
#
# Copyright (C) 2006-2027 Dominic Ford <coders@pyxplot.org.uk>
#
# $Id$
#
# Pyxplot is free software; you can redistribute it and/or modify it under the
# terms of the GNU General Public License as published by the Free Software
# Foundation; either version 3 of the License, or (at your option) any later
# version.
#
# You should have received a copy of the GNU General Public License along with
# Pyxplot; if not, write to the Free Software Foundation, Inc., 51 Franklin
# Street, Fifth Floor, Boston, MA  02110-1301, USA

# ----------------------------------------------------------------------------

# Builds a container in which Pyxplot is installed, together with everything it depends upon:
#
#     docker build -t pyxplot:0.10.0 .
#
# To run the script <myscript.ppl>, which is in the current directory:
#
#     docker run --rm -v "$PWD":/data --user $(id -u):$(id -g) pyxplot:0.10.0 pyxplot myscript.ppl

FROM ubuntu:26.04

# Install the software which Pyxplot depends upon. ca-certificates allows wget to fetch data files from https URLs.
# Ghostview is left out, because there is no display to show plots on.
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        ca-certificates gcc ghostscript imagemagick libc6-dev libcfitsio-dev libfftw3-dev libgsl-dev \
        libkpathsea-dev libpng-dev libreadline-dev libxml2-dev make pkgconf poppler-utils python3 \
        texlive-fonts-recommended texlive-latex-extra texlive-latex-recommended wget zlib1g-dev \
    && rm -rf /var/lib/apt/lists/*

# Interpret text as UTF-8, and allow any user to run Pyxplot, including those without a home directory
ENV LANG=C.UTF-8 HOME=/tmp

# Build and install Pyxplot
WORKDIR /pyxplot
COPY . .
RUN ./configure && make -j"$(nproc)" && make install

# Scripts and data files are mounted here
WORKDIR /data
CMD ["pyxplot"]
