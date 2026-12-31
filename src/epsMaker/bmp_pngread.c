// bmp_pngread.c
//
// The code in this file is part of Pyxplot
// <http://www.pyxplot.org.uk>
//
// Copyright (C) 2006-2027 Dominic Ford <coders@pyxplot.org.uk>
//               2008-2013 Ross Church
//
//               2009-2010 Michael Rutter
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

// Reads PNG image files for the image command (eps_image.c) using libpng, decoding them into the bitmap_data structure
// used by Pyxplot's image code. 16-bit channels are reduced to 8 bits, alpha channels are blended onto the image's
// background color (or white), and a single fully transparent palette entry or color is kept as the image's transparent
// color. Edited from code kindly contributed to Pyxplot by Michael Rutter.

#define _PPL_BMP_PNGREAD_C 1

#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <png.h>

#include "coreUtils/memAlloc.h"
#include "stringTools/asciidouble.h"
#include "coreUtils/errorReport.h"

#include "epsMaker/bmp_image.h"
#include "epsMaker/bmp_pngread.h"

//! blend - Blend a color component of a partially transparent pixel with the background color
//! \param [in] value - The value of the color component of the pixel
//! \param [in] background - The value of the color component of the background
//! \param [in] alpha - The opacity of the pixel; 0=transparent; 255=opaque
//! \return The blended color component, rounded to the nearest integer

static unsigned char blend(const unsigned char value, const unsigned char background, const unsigned char alpha) {
    return (value * alpha + background * (255 - alpha) + 127) / 255;
}

//! separateAlpha - Separate the alpha channel of an image from its colors, and blend the colors with a background color
//! for use where partial transparency is not possible
//! \param [in] ec - The error-reporting context
//! \param [in,out] image - The image, whose <data> has an alpha channel following the color components of each pixel
//! \param [in] Npixels - The number of pixels in the image
//! \param [in] Ncomp - The number of color components of each pixel, not including the alpha channel
//! \param [in] background - The components of the background color
//! \return Zero on success, or one if memory allocation failed

static int separateAlpha(pplerr_context *ec, bitmap_data *image, const long Npixels, const int Ncomp,
                         const unsigned char background[3]) {
    const unsigned char *in = image->data;
    unsigned char *const blended = (unsigned char *) ppl_memAlloc(Npixels * Ncomp);
    unsigned char *const unblended = (unsigned char *) ppl_memAlloc(Npixels * Ncomp);
    unsigned char *const alpha = (unsigned char *) ppl_memAlloc(Npixels);
    int opaque = 1; // Flag indicating whether every pixel is opaque
    // Failure to allocate memory is reported as an error
    if ((blended == NULL) || (unblended == NULL) || (alpha == NULL)) {
        ppl_error(ec, ERR_MEMORY, -1, -1, "Out of memory");
        return 1;
    }

    // Separate the components of each pixel
    for (long i = 0; i < Npixels; i++, in += Ncomp + 1) {
        alpha[i] = in[Ncomp];
        if (alpha[i] != 255) opaque = 0;
        for (int j = 0; j < Ncomp; j++) {
            unblended[Ncomp * i + j] = in[j];
            blended[Ncomp * i + j] = blend(in[j], background[j], alpha[i]);
        }
    }
    image->data = blended;
    // If the image turns out not to use its alpha channel, it can be drawn like any other
    if (!opaque) {
        image->alpha = alpha;
        image->unblended = unblended;
        image->unblendedColour = image->colour;
    }
    return 0;
}

//! ppl_bmp_pngread - Read a PNG image file using libpng. On failure, an error is reported and <image->data> is set to
//! NULL.
//! \param [in] ec - The error-reporting context
//! \param [in] in - The file handle of the PNG image
//! \param [in] image - The image structure into which the image is read

void ppl_bmp_pngread(pplerr_context *ec, FILE *in, bitmap_data *image) {
    // Variables describing the image
    char msg[PPL_MSG_LENGTH];
    int ncols, ntrans, i;
    int useAlpha; // Flag indicating whether the image has an alpha channel, or is converted to have one
    unsigned char backgroundRGB[3] = {255, 255, 255}; // The color to blend with; white unless the file defines one
    image->alpha = image->unblended = NULL;
    static unsigned char index[3];
    png_bytep trans_colours;
    png_color_16p trans_val;
    png_color_16p backgndp;
    png_colorp palette;

    // Log progress in debugging mode
    if (DEBUG) ppl_log(ec, "Beginning to decode PNG image file");

    // Initialise libpng data structures
    png_structp png_ptr = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    // Failure to allocate memory is reported as an error
    if (png_ptr == NULL) {
        ppl_error(ec, ERR_MEMORY, -1, -1, "Out of memory");
        return;
    }

    // Create libpng's description of the image
    png_infop info_ptr = png_create_info_struct(png_ptr);
    // Failure to allocate memory is reported as an error
    if (info_ptr == NULL) {
        ppl_error(ec, ERR_MEMORY, -1, -1, "Out of memory");
        return;
    }

    // libpng reports errors by jumping back to here
    if (setjmp(png_jmpbuf(png_ptr))) {
        ppl_error(ec, ERR_FILE, -1, -1, "libpng could not decode PNG image file, which may be damaged");
        image->data = NULL; // Do not draw a partially decoded image
        return;
    }

    // Read from the file, whose first three bytes have already been read to identify it
    png_init_io(png_ptr, in);
    png_set_sig_bytes(png_ptr, 3); // Three bytes consumed before this routine was called

    // Let libpng read header, and deal with outcome
    png_read_info(png_ptr, info_ptr);

    // Read the size and type of the image
    unsigned width = png_get_image_width(png_ptr, info_ptr);
    unsigned height = png_get_image_height(png_ptr, info_ptr);
    int depth = png_get_bit_depth(png_ptr, info_ptr);
    const int png_colour_type = png_get_color_type(png_ptr, info_ptr);

    // Log the size in debugging mode
    if (DEBUG) {
        ppl_snprintfTrunc(msg, sizeof(msg), "Size %dx%d", width, height);
        ppl_log(ec, msg);
    }
    // Log the depth in debugging mode
    if (DEBUG) {
        ppl_snprintfTrunc(msg, sizeof(msg), "Depth %d", depth);
        ppl_log(ec, msg);
    }

    // Reduce 16-bit channels to 8 bits
    const int stripped16 = (depth == 16);
    if (depth == 16) {
        if (DEBUG) ppl_log(ec, "Reducing 16 bit per components to 8 bits");
        png_set_strip_16(png_ptr);
        depth = 8;
    }

    // Find out whether the image has an alpha channel
    useAlpha = ((png_colour_type & PNG_COLOR_MASK_ALPHA) != 0);

    // The palette of a paletted image may have transparent colors. A single completely transparent color is handled
    // below. Otherwise, convert the image to RGB with an alpha channel.
    if ((png_colour_type == PNG_COLOR_TYPE_PALETTE) &&
        png_get_tRNS(png_ptr, info_ptr, &trans_colours, &ntrans, &trans_val)) {
        int Ntransparent = 0, Npartial = 0;
        for (i = 0; i < ntrans; i++)
            if (trans_colours[i] == 0) Ntransparent++;
            else if (trans_colours[i] != 255) Npartial++;
        if ((Ntransparent > 1) || (Npartial > 0)) {
            if (DEBUG) ppl_log(ec, "Converting paletted image to RGB with an alpha channel");
            png_set_palette_to_rgb(png_ptr);
            png_set_tRNS_to_alpha(png_ptr);
            useAlpha = 1;
            depth = 8;
        }
    }

    // Find the background color with which to blend transparent pixels where partial transparency is not possible
    if (useAlpha) {
        if (DEBUG) ppl_log(ec, "PNG uses transparency");
        // Use the background color defined in the file, if there is one
        if (png_get_bKGD(png_ptr, info_ptr, &backgndp)) {
            const int shift = stripped16 ? 8 : 0; // The background color has the same depth as the image
            if (DEBUG) ppl_log(ec, "PNG defines a background colour");
            // The background may be a palette entry, a grey level, or an RGB color
            if (png_colour_type == PNG_COLOR_TYPE_PALETTE) {
                if (png_get_PLTE(png_ptr, info_ptr, &palette, &ncols) && (backgndp->index < ncols)) {
                    backgroundRGB[0] = palette[backgndp->index].red;
                    backgroundRGB[1] = palette[backgndp->index].green;
                    backgroundRGB[2] = palette[backgndp->index].blue;
                }
            } else if (png_colour_type == PNG_COLOR_TYPE_GRAY_ALPHA) {
                backgroundRGB[0] = backgndp->gray >> shift;
            } else {
                backgroundRGB[0] = backgndp->red >> shift;
                backgroundRGB[1] = backgndp->green >> shift;
                backgroundRGB[2] = backgndp->blue >> shift;
            }
        } else if (DEBUG) ppl_log(ec, "PNG does not define a background colour");
    }

    // Greyscale or RGB images
    if ((png_colour_type == PNG_COLOR_TYPE_GRAY) || (png_colour_type == PNG_COLOR_TYPE_GRAY_ALPHA))
        image->colour = BMP_COLOUR_GREY;
    if ((png_colour_type == PNG_COLOR_TYPE_RGB) || (png_colour_type == PNG_COLOR_TYPE_RGB_ALPHA) ||
        ((png_colour_type == PNG_COLOR_TYPE_PALETTE) && useAlpha))
        image->colour = BMP_COLOUR_RGB;

    // Paletted images: copy the palette
    if ((png_colour_type == PNG_COLOR_TYPE_PALETTE) && (!useAlpha)) {
        image->type = BMP_COLOUR_PALETTE;
        image->colour = BMP_COLOUR_PALETTE;
        i = png_get_PLTE(png_ptr, info_ptr, &palette, &ncols);
        // Report a paletted image with no palette
        if (i == 0) {
            ppl_error(ec, ERR_FILE, -1, -1, "PNG image file claims to be paletted, but no palette was found");
            return;
        }
        image->pal_len = ncols;
        image->palette = (unsigned char *) ppl_memAlloc(ncols * 3);
        // Failure to allocate memory is reported as an error
        if (image->palette == NULL) {
            ppl_error(ec, ERR_MEMORY, -1, -1, "Out of memory");
            return;
        }
        // Copy each color of the palette
        for (i = 0; i < ncols; i++) {
            *(image->palette + 3 * i) = palette[i].red;
            *(image->palette + 3 * i + 1) = palette[i].green;
            *(image->palette + 3 * i + 2) = palette[i].blue;
        }
        // Log the size of the palette in debugging mode
        if (DEBUG) {
            ppl_snprintfTrunc(msg, sizeof(msg), "PNG image file contains a palette of %d colours", ncols);
            ppl_log(ec, msg);
        }
    } else {
        image->type = BMP_COLOUR_BMP;
    }

    // Update png info to reflect any requested conversions (e.g. 16 bit to 8 bit or Alpha to non-alpha
    png_set_interlace_handling(png_ptr); // Interlaced images are read in several passes
    png_read_update_info(png_ptr, info_ptr);

    // Now rowbytes will reflect what we will get, not what we had originally
    unsigned row_bytes = png_get_rowbytes(png_ptr, info_ptr);

    // Refuse images which are too big to fit in memory, whose size may overflow
    if (((double) row_bytes) * height > INT_MAX) {
        ppl_error(ec, ERR_FILE, -1, -1, "PNG image is too large");
        return;
    }

    // Allocate block of memory for uncompressed image
    image->data = (unsigned char *) ppl_memAlloc(row_bytes * height);
    // Failure to allocate memory is reported as an error
    if (image->data == NULL) {
        ppl_error(ec, ERR_MEMORY, -1, -1, "Out of memory");
        return;
    }
    // libpng does not write the unused bits at the end of each row of images with less than eight bits per pixel, so
    // zero them, to make the compressed output reproducible
    memset(image->data, 0, row_bytes * height);

    // libpng requires a separate pointer to each row of image
    png_bytep *row_ptrs = (png_bytep *) ppl_memAlloc(height * sizeof(png_bytep));
    // Failure to allocate memory is reported as an error
    if (row_ptrs == NULL) {
        ppl_error(ec, ERR_MEMORY, -1, -1, "Out of memory");
        image->data = NULL;
        return;
    }

    // Point to each row of the image
    for (i = 0; i < height; i++) row_ptrs[i] = image->data + row_bytes * i;

    // Get uncompressed image
    png_read_image(png_ptr, row_ptrs);

    // Free everything we don't need
    png_read_end(png_ptr, NULL);

    // Separate the alpha channel from the colors
    if (useAlpha) {
        const int Ncomp = (image->colour == BMP_COLOUR_RGB) ? 3 : 1;
        if (separateAlpha(ec, image, ((long) width) * height, Ncomp, backgroundRGB)) {
            image->data = NULL;
            return;
        }
        row_bytes = width * Ncomp;
    }

    // Images without an alpha channel may have a single color which is transparent
    else if (png_get_valid(png_ptr, info_ptr, PNG_INFO_tRNS)) {
        if (DEBUG) ppl_log(ec, "PNG has transparency");
        png_get_tRNS(png_ptr, info_ptr, &trans_colours, &ntrans, &trans_val);
        // Log the number of transparent entries in debugging mode
        if (DEBUG) {
            ppl_snprintfTrunc(msg, sizeof(msg), "PNG has %d transparent entries in palette", ntrans);
            ppl_log(ec, msg);
        }
        // In a paletted image, find the transparent entry, if there is one
        if (png_colour_type == PNG_COLOR_TYPE_PALETTE) {
            for (i = 0; (i < ntrans) && (trans_colours[i] != 0); i++);
            if (i < ntrans) {
                image->trans = index;
                *image->trans = i;
            }
        } else {
            image->trans = index;
            *image->trans = trans_val->gray;
            if (image->colour == BMP_COLOUR_RGB) {
                image->trans[0] = trans_val->red;
                image->trans[1] = trans_val->green;
                image->trans[2] = trans_val->blue;
            }
            // The most significant byte was kept when 16-bit channels were reduced to 8 bits
            if (stripped16) {
                image->trans[0] = ((image->colour == BMP_COLOUR_RGB) ? trans_val->red : trans_val->gray) >> 8;
                image->trans[1] = trans_val->green >> 8;
                image->trans[2] = trans_val->blue >> 8;
            }
        }
    }
    png_destroy_read_struct(&png_ptr, &info_ptr, (png_infopp) NULL);

    // Put all necessary information into the output data structure
    image->data_len = ((long) row_bytes) * height;
    image->height = height;
    image->width = width;
    image->depth = depth;
    if (image->colour == BMP_COLOUR_RGB) image->depth *= 3;
    return;
}
