// bmp_image.h
//
// The code in this file is part of Pyxplot
// <http://www.pyxplot.org.uk>
//
// Copyright (C) 2006-2027 Dominic Ford <coders@pyxplot.org.uk>
//               2008-2013 Ross Church
//
// $Id$
//
// Pyxplot is free software; you can redistribute it and/or modify it under the
// terms of the GNU General Public License as published by the Free Software
// Foundation; either version 2 of the License, or (at your option) any later
// version.
//
// You should have received a copy of the GNU General Public License along with
// Pyxplot; if not, write to the Free Software Foundation, Inc., 51 Franklin
// Street, Fifth Floor, Boston, MA  02110-1301, USA

// ----------------------------------------------------------------------------

#ifndef _BMP_IMAGE_H
#define _BMP_IMAGE_H 1

// Colour channel configurations

#define BMP_COLOUR_BMP     1001
#define BMP_COLOUR_PALETTE 1002
#define BMP_COLOUR_GREY    1003
#define BMP_COLOUR_RGB     1004

// Image compression types

#define BMP_ENCODING_NULL  1100
#define BMP_ENCODING_LZW   1101
#define BMP_ENCODING_FLATE 1102
#define BMP_ENCODING_DCT   1103


typedef struct bitmap_data {
    unsigned char *data, *palette, *trans;
    // Images with an alpha channel have two additional arrays; otherwise, these are NULL. In such images, <data> holds
    // the image blended with its background color, for use where partial transparency is not possible.
    unsigned char *alpha; // The opacity of each pixel, one byte per pixel; 0=transparent; 255=opaque
    unsigned char *unblended; // The colors of the pixels before blending, with one byte per color component
    int unblendedColour; // Whether <unblended> is BMP_COLOUR_GREY or BMP_COLOUR_RGB
    unsigned long data_len;
    int pal_len, width, height, depth, type, colour, TargetCompression, flags;
    double XDPI, YDPI;
} bitmap_data;

#endif
