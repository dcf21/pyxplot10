// eps_softmask.c
//
// The code in this file is part of Pyxplot
// <http://www.pyxplot.org.uk>
//
// Copyright (C) 2006-2026 Dominic Ford <coders@pyxplot.org.uk>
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

// Writes bitmap images which have an alpha channel to postscript, for the image command (eps_image.c) and colormaps
// (eps_plot_colormap.c).
//
// Which method is used to draw them depends on what the postscript interpreter supports, and is chosen when the
// postscript is run:
//
// * Without Ghostscript's transparency extensions (see canvasDraw.c), a masked image (ImageType 3) is used. This is part
//   of the postscript language, and works everywhere, but each pixel is either drawn or not. Partially transparent
//   pixels are drawn blended with the image's background color.
// * When Ghostscript produces pdf output, a soft-masked image (ImageType 103) is used. This is stored in the pdf file as
//   an image with an alpha channel.
// * When Ghostscript produces bitmap output, it neither supports soft-masked images, nor draws masked images correctly
//   when compositing transparent objects. Instead, the alpha channel is drawn into a transparency mask, through which
//   the image is then drawn.

#define _PPL_EPS_SOFTMASK_C 1

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "coreUtils/errorReport.h"
#include "coreUtils/memAlloc.h"

#include "epsMaker/bmp_a85.h"
#include "epsMaker/bmp_image.h"
#include "epsMaker/eps_comm.h"
#include "epsMaker/eps_softmask.h"

//! deflateData - Compress a block of data with zlib
//! \param [in] x - The state of the EPS/PS rendering process for the canvas currently being drawn
//! \param [in,out] data - The data to compress; set to point to the compressed data
//! \param [in,out] len - The length of the data, in bytes; set to the length of the compressed data
//! \return Zero on success, or one if an error was reported

static int deflateData(EPSComm *x, unsigned char **data, unsigned long *len) {
    uLongf zlen = compressBound(*len);
    unsigned char *const out = (unsigned char *) ppl_memAlloc(zlen);
    // Failure to allocate memory is reported as an error
    if (out == NULL) {
        ppl_error(&x->c->errcontext, ERR_MEMORY, -1, -1, "Out of memory");
        return 1;
    }
    // Report a failure of zlib
    if (compress2(out, &zlen, *data, *len, 9) != Z_OK) {
        ppl_error(&x->c->errcontext, ERR_INTERNAL, -1, -1, "zlib could not compress image data");
        return 1;
    }
    *data = out;
    *len = zlen;
    return 0;
}

//! writeMask - Write the mask of an image to the postscript output, as a stream which can be read when the image is
//! drawn
//! \param [in] x - The state of the EPS/PS rendering process for the canvas currently being drawn
//! \param [in] name - The name of the postscript variable in which to store the stream
//! \param [in] data - The mask
//! \param [in] len - The length of the mask, in bytes
//! \return Zero on success, or one if an error was reported

static int writeMask(EPSComm *x, const char *name, unsigned char *data, unsigned long len) {
    if (deflateData(x, &data, &len)) return 1;
    // The data are read as soon as the last filter is created, so this must be the last thing on the line
    fprintf(x->epsbuffer,
            "{/%s currentfile /ASCII85Decode filter /FlateDecode filter /ReusableStreamDecode filter def} exec\n",
            name);
    ppl_bmp_A85(&x->c->errcontext, x->epsbuffer, data, len);
    return 0;
}

//! writeImageDict - Write a postscript dictionary which describes either the colors of an image, or its mask
//! \param [in] x - The state of the EPS/PS rendering process for the canvas currently being drawn
//! \param [in] img - The image, from which the size is taken
//! \param [in] source - Postscript code which returns the stream to read the data from
//! \param [in] bits - The number of bits per component
//! \param [in] decode - The decode array, which maps the data onto the range of values of each component
//! \param [in] smooth - Flag indicating whether the image should be interpolated

static void writeImageDict(const EPSComm *x, const bitmap_data *img, const char *source, const int bits,
                           const char *decode, const unsigned char smooth) {
    fprintf(x->epsbuffer, "<<\n /ImageType 1\n /Width %d\n /Height %d\n /ImageMatrix [%d 0 0 %d 0 %d]\n", img->width,
            img->height, img->width, -img->height, img->height);
    fprintf(x->epsbuffer, " /DataSource %s\n /BitsPerComponent %d\n /Decode [%s]\n%s>>\n", source, bits, decode,
            smooth ? " /Interpolate true\n" : "");
}

//! writeColorSpace - Write postscript commands to select the color space of an image, including its palette if it has
//! one
//! \param [in] x - The state of the EPS/PS rendering process for the canvas currently being drawn
//! \param [in] img - The image

static void writeColorSpace(const EPSComm *x, const bitmap_data *img) {
    if (img->colour == BMP_COLOUR_RGB) fprintf(x->epsbuffer, "/DeviceRGB setcolorspace\n");
    else if (img->colour == BMP_COLOUR_GREY) fprintf(x->epsbuffer, "/DeviceGray setcolorspace\n");
    else {
        fprintf(x->epsbuffer, "[/Indexed /DeviceRGB %d <~\n", img->pal_len - 1);
        ppl_bmp_A85(&x->c->errcontext, x->epsbuffer, img->palette, 3 * img->pal_len);
        fprintf(x->epsbuffer, "] setcolorspace\n");
    }
}

//! writeDataDict - Write a postscript dictionary which describes the colors of an image, whose data must follow the
//! command which draws it
//! \param [in] x - The state of the EPS/PS rendering process for the canvas currently being drawn
//! \param [in] img - The image
//! \param [in] smooth - Flag indicating whether the image should be interpolated

static void writeDataDict(const EPSComm *x, const bitmap_data *img, const unsigned char smooth) {
    char decode[32] = "0 1";
    int bits = img->depth;
    if (img->colour == BMP_COLOUR_RGB) {
        strcpy(decode, "0 1 0 1 0 1");
        bits = 8;
    }
    // The values in a paletted image are indices into the palette, and are not rescaled
    else if (img->colour == BMP_COLOUR_PALETTE)
        snprintf(decode, sizeof(decode), "0 %d", (1 << bits) - 1);
    writeImageDict(x, img, "currentfile /ASCII85Decode filter /FlateDecode filter", bits, decode, smooth);
}

//! writeMaskedImage - Write postscript commands which draw an image, excepting any pixels which are completely
//! transparent. These work in any postscript interpreter.
//! \param [in] x - The state of the EPS/PS rendering process for the canvas currently being drawn
//! \param [in] img - The image
//! \param [in] smooth - Flag indicating whether the image should be interpolated

static void writeMaskedImage(const EPSComm *x, const bitmap_data *img, const unsigned char smooth) {
    writeColorSpace(x, img);
    fprintf(x->epsbuffer, "<<\n/ImageType 3\n/InterleaveType 3\n/DataDict ");
    writeDataDict(x, img, smooth);
    fprintf(x->epsbuffer, "/MaskDict ");
    writeImageDict(x, img, "pplMask", 1, "0 1", 0);
    fprintf(x->epsbuffer, ">> image\n");
}

//! writeSoftMaskedImage - Write postscript commands which draw an image with an alpha channel in Ghostscript's pdf
//! output
//! \param [in] x - The state of the EPS/PS rendering process for the canvas currently being drawn
//! \param [in] img - The image
//! \param [in] smooth - Flag indicating whether the image should be interpolated

static void writeSoftMaskedImage(const EPSComm *x, const bitmap_data *img, const unsigned char smooth) {
    writeColorSpace(x, img);
    fprintf(x->epsbuffer, "<<\n/ImageType 103\n/DataDict ");
    writeDataDict(x, img, smooth);
    fprintf(x->epsbuffer, "/OpacityMaskDict ");
    writeImageDict(x, img, "pplSoftMask", 8, "0 1", smooth);
    // The mask dictionary itself must state that the mask is a separate stream
    fprintf(x->epsbuffer, "dup /InterleaveType 3 put\n>> image\n");
}

//! writeImageThroughMask - Write postscript commands which draw an image with an alpha channel in Ghostscript's bitmap
//! output
//! \param [in] x - The state of the EPS/PS rendering process for the canvas currently being drawn
//! \param [in] img - The image
//! \param [in] partial - Flag indicating whether any pixels are partially transparent. If not, the one-bit mask is used.
//! \param [in] smooth - Flag indicating whether the image should be interpolated

static void writeImageThroughMask(const EPSComm *x, const bitmap_data *img, const int partial,
                                  const unsigned char smooth) {
    // Ghostscript 10 leaves the argument of .begintransparencymaskimage on the stack, and so clear it
    fprintf(x->epsbuffer, "/DeviceGray setcolorspace\nmark << >> .begintransparencymaskimage cleartomark\n");
    fprintf(x->epsbuffer, "/DeviceGray setcolorspace\n");
    // Bits are set in the one-bit mask where pixels are transparent
    if (partial) writeImageDict(x, img, "pplSoftMask", 8, "0 1", smooth);
    else writeImageDict(x, img, "pplMask", 1, "1 0", 0);
    fprintf(x->epsbuffer, "image\n0 .endtransparencymask\n<< /Isolated true >> 0 0 1 1 .begintransparencygroup\n");
    writeColorSpace(x, img);
    writeDataDict(x, img, smooth);
    fprintf(x->epsbuffer, "image\n.endtransparencygroup\n");
}

//! eps_softmask_writeImage - Write a bitmap image which has an alpha channel to the postscript output, filling the
//! unit square
//! \param [in] x - The state of the EPS/PS rendering process for the canvas currently being drawn
//! \param [in] img - The image. The data are replaced with a compressed copy
//! \param [in] smooth - Flag indicating whether the image should be interpolated

void eps_softmask_writeImage(EPSComm *x, bitmap_data *img, const unsigned char smooth) {
    // Postscript code to test whether the output is a pdf file, and to skip the data of an image which isn't drawn
    const char *const isPdf =
            "currentpagedevice /OutputDevice 2 copy known {get /pdfwrite eq} {pop pop false} ifelse";
    const char *const skipData = "{currentfile /ASCII85Decode filter flushfile}";
    const long Npixels = ((long) img->width) * img->height;
    const long rowBytes = (img->width + 7) / 8; // The length of each row of the one-bit mask
    int partial = 0; // Flag indicating whether any pixels are partially transparent

    // Make a mask with one bit per pixel, whose bits are set where pixels are completely transparent
    unsigned char *const mask = (unsigned char *) ppl_memAlloc(rowBytes * img->height);
    // Failure to allocate memory is reported as an error
    if (mask == NULL) {
        ppl_error(&x->c->errcontext, ERR_MEMORY, -1, -1, "Out of memory");
        return;
    }
    memset(mask, 0, rowBytes * img->height);
    for (long j = 0; j < img->height; j++)
        // Consider each pixel of each row
        for (long i = 0; i < img->width; i++) {
            const unsigned char alpha = img->alpha[j * img->width + i];
            if (alpha == 0) mask[j * rowBytes + i / 8] |= 0x80 >> (i % 8);
            else if (alpha != 255) partial = 1;
        }

    // Write the masks first, since the data of the image itself must follow the command which draws it
    if (deflateData(x, &img->data, &img->data_len)) return;
    if (writeMask(x, "pplMask", mask, rowBytes * img->height)) return;

    // Images with partially transparent pixels
    if (partial) {
        // A description of the image before it was blended with its background color
        bitmap_data soft = *img;
        soft.data = img->unblended;
        soft.colour = img->unblendedColour;
        soft.depth = (soft.colour == BMP_COLOUR_RGB) ? 24 : 8;
        soft.data_len = Npixels * soft.depth / 8;
        if (deflateData(x, &soft.data, &soft.data_len)) return;
        if (writeMask(x, "pplSoftMask", img->alpha, Npixels)) return;
        x->transparencyUsed = 1; // The variable pplTransparent is defined in the prolog if this is set

        // If transparency is available, draw the unblended image. Otherwise skip its data.
        fprintf(x->epsbuffer, "pplTransparent {\n%s {\n", isPdf);
        writeSoftMaskedImage(x, &soft, smooth);
        fprintf(x->epsbuffer, "} {\n");
        writeImageThroughMask(x, &soft, 1, smooth);
        fprintf(x->epsbuffer, "} ifelse\n} %s ifelse\n", skipData);
        ppl_bmp_A85(&x->c->errcontext, x->epsbuffer, soft.data, soft.data_len);

        // If transparency is not available, draw the blended image
        fprintf(x->epsbuffer, "pplTransparent %s {\n", skipData);
        writeMaskedImage(x, img, smooth);
        fprintf(x->epsbuffer, "} ifelse\n");
    }

    // Images whose pixels are all either opaque or completely transparent do not themselves need transparency. The
    // variable pplTransparent is only defined if something else on the canvas does.
    else {
        fprintf(x->epsbuffer, "/pplTransparent where {pop pplTransparent {%s not} {false} ifelse} {false} ifelse {\n",
                isPdf);
        writeImageThroughMask(x, img, 0, smooth);
        fprintf(x->epsbuffer, "} {\n");
        writeMaskedImage(x, img, smooth);
        fprintf(x->epsbuffer, "} ifelse\n");
    }
    ppl_bmp_A85(&x->c->errcontext, x->epsbuffer, img->data, img->data_len);
}
