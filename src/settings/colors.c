// colors.c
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

// Converts the colors which users specify in commands, e.g. "with color red" or "with color 3", into the components
// which Pyxplot draws with. A color may be a color object, a number referring to the current palette, or an expression
// to be evaluated for each data point. This is used by every command which draws in color, e.g. plot, arrow and text.

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <limits.h>
#include <unistd.h>

#include <gsl/gsl_math.h>

#include "coreUtils/errorReport.h"
#include "stringTools/asciidouble.h"
#include "expressions/expCompile_fns.h"
#include "expressions/traceback_fns.h"
#include "parser/cmdList.h"
#include "parser/parser.h"
#include "settings/colors.h"
#include "settings/epsColors.h"
#include "settings/settingTypes.h"
#include "userspace/context.h"
#include "userspace/pplObj.h"
#include "userspace/pplObjCmp.h"
#include "userspace/unitsDisp.h"
#include "pplConstants.h"

//! ppl_colorFromDict - Read a color or fill color specified in a parsed command, and report an error if it is
//! invalid
//! \param [in] c - The Pyxplot context
//! \param [in] in - The parser output for the command
//! \param [in] pl - The parsed command line
//! \param [in] ptab - Table mapping parser variable indices onto positions in <in->stk>
//! \param [in] stkbase - Offset to add to positions in <in->stk>
//! \param [in] fillColor - If true, read the fill color; otherwise read the line color
//! \param [out] outcol - Set to the color's palette index or named color number, if it has one
//! \param [out] outcolspace - Set to the color space (SW_COLSPACE_*) of the color components
//! \param [out] EXPoutcol - Set to an expression to evaluate to obtain the color, if it depends on data
//! \param [out] outcol1 - Set to the first component of the color
//! \param [out] outcol2 - Set to the second component of the color
//! \param [out] outcol3 - Set to the third component of the color
//! \param [out] outcol4 - Set to the fourth component of the color (CMYK only)
//! \param [out] outalpha - Set to the opacity of the color, from 0 (transparent) to 1 (opaque)
//! \param [out] USEcol - Set to true if <outcol> was set
//! \param [out] USEcol1234 - Set to true if the color components <outcol1>...<outcol4> were set
//! \return Zero on success, or one if the color was invalid

int ppl_colorFromDict(ppl_context *c, const parserOutput *in, const parserLine *pl, const int *ptab, int stkbase,
                      const int fillColor, int *outcol, int *outcolspace, pplExpr **EXPoutcol, double *outcol1,
                      double *outcol2, double *outcol3, double *outcol4, double *outalpha, unsigned char *USEcol,
                      unsigned char *USEcol1234) {
    const int pos = ptab[fillColor ? PARSE_INDEX_fillcolor : PARSE_INDEX_color];
    const pplObj *col = &in->stk[stkbase + pos];
    char msg[PPL_MSG_LENGTH];
    if (pos < 0) return 0;
    const int s = ppl_colorFromObj(c, col, outcol, outcolspace, EXPoutcol, outcol1, outcol2, outcol3, outcol4, outalpha,
                                   USEcol, USEcol1234, msg);
    if (s) ppl_error(&c->errcontext, ERR_INTERNAL, -1, -1, msg);
    return s;
}

//! ppl_colorFromObj - Convert a Pyxplot object describing a color into its components. The object may be a color
//! object, a palette index, or an expression to be evaluated later.
//! \param [in] c - The Pyxplot context
//! \param [in] col - The object describing the color
//! \param [out] outcol - Set to the color's palette index or named color number, if it has one
//! \param [out] outcolspace - Set to the color space (SW_COLSPACE_*) of the color components
//! \param [out] EXPoutcol - Set to an expression to evaluate to obtain the color, if it depends on data
//! \param [out] outcol1 - Set to the first component of the color
//! \param [out] outcol2 - Set to the second component of the color
//! \param [out] outcol3 - Set to the third component of the color
//! \param [out] outcol4 - Set to the fourth component of the color (CMYK only)
//! \param [out] outalpha - Set to the opacity of the color, from 0 (transparent) to 1 (opaque)
//! \param [out] USEcol - Set to true if <outcol> was set
//! \param [out] USEcol1234 - Set to true if the color components <outcol1>...<outcol4> were set
//! \param [out] errText - Character buffer of at least PPL_MSG_LENGTH bytes, into which an error message is written
//! if the object did not describe a valid color (may be NULL)
//! \return Zero on success, or one if the object did not describe a valid color

int ppl_colorFromObj(ppl_context *c, const pplObj *col, int *outcol, int *outcolspace, pplExpr **EXPoutcol,
                     double *outcol1, double *outcol2, double *outcol3, double *outcol4, double *outalpha,
                     unsigned char *USEcol, unsigned char *USEcol1234, char *errText) {
    // The color may be specified in several ways, distinguished by the type of the object
    switch (col->objType) {
        case PPLOBJ_ZOM: // no color specified
            return 0;
        case PPLOBJ_NUM: // color specified as palette index
        {
            int j;
            // A number refers to a color in the palette, counting from 1 and wrapping around at the end of the palette.
            // A fractional number mixes the two palette colors either side of it; e.g. 1.5 is halfway between colors 1
            // and 2. j is the length of the palette.
            for (j = 1; j < PALETTE_LENGTH; j++)
                if (c->set->palette_current[j] == -1) break;
            int k1 = (int) floor(col->real);
            if (k1 > INT_MAX - 8) k1 = INT_MAX - 8;
            if (k1 < INT_MIN + 8) k1 = INT_MIN + 8;
            const int k2 = k1 + 1; // Mix color indexes k1 and k2
            double w2 = col->real - k1; // weights for two colors
            if (w2 <= 0) w2 = 0;
            if (w2 >= 1) w2 = 1;
            const double w1 = 1 - w2;
            int palette_index1 = (k1 - 1) % j;
            while (palette_index1 < 0) palette_index1 += j;
            int palette_index2 = (k2 - 1) % j;
            while (palette_index2 < 0) palette_index2 += j;

            {
                double r1, g1, b1, r2, g2, b2;
                double i11, i12, i13, i14, i21, i22, i23, i24;
                double a1 = 1, a2 = 1; // The opacities of the two colors; named colors are always opaque
                int s1, s2;
                // Fetch the first of the two palette colors being mixed: named colors are stored as color numbers, and
                // other colors as components in some color space
                if (c->set->palette_current[palette_index1] > 0) {
                    s1 = SW_COLSPACE_CMYK;
                    i11 = *(double *) ppl_fetchSettingName(&c->errcontext, c->set->palette_current[palette_index1],
                                                           SW_COLOR_INT, (void *) SW_COLOR_CMYK_C, sizeof(double));
                    i12 = *(double *) ppl_fetchSettingName(&c->errcontext, c->set->palette_current[palette_index1],
                                                           SW_COLOR_INT, (void *) SW_COLOR_CMYK_M, sizeof(double));
                    i13 = *(double *) ppl_fetchSettingName(&c->errcontext, c->set->palette_current[palette_index1],
                                                           SW_COLOR_INT, (void *) SW_COLOR_CMYK_Y, sizeof(double));
                    i14 = *(double *) ppl_fetchSettingName(&c->errcontext, c->set->palette_current[palette_index1],
                                                           SW_COLOR_INT, (void *) SW_COLOR_CMYK_K, sizeof(double));
                } else {
                    s1 = c->set->paletteS_current[palette_index1];
                    i11 = c->set->palette1_current[palette_index1];
                    i12 = c->set->palette2_current[palette_index1];
                    i13 = c->set->palette3_current[palette_index1];
                    i14 = c->set->palette4_current[palette_index1];
                    a1 = c->set->paletteA_current[palette_index1];
                }
                // Fetch the second of the two palette colors being mixed, in the same way
                if (c->set->palette_current[palette_index2] > 0) {
                    s2 = SW_COLSPACE_CMYK;
                    i21 = *(double *) ppl_fetchSettingName(&c->errcontext, c->set->palette_current[palette_index2],
                                                           SW_COLOR_INT, (void *) SW_COLOR_CMYK_C, sizeof(double));
                    i22 = *(double *) ppl_fetchSettingName(&c->errcontext, c->set->palette_current[palette_index2],
                                                           SW_COLOR_INT, (void *) SW_COLOR_CMYK_M, sizeof(double));
                    i23 = *(double *) ppl_fetchSettingName(&c->errcontext, c->set->palette_current[palette_index2],
                                                           SW_COLOR_INT, (void *) SW_COLOR_CMYK_Y, sizeof(double));
                    i24 = *(double *) ppl_fetchSettingName(&c->errcontext, c->set->palette_current[palette_index2],
                                                           SW_COLOR_INT, (void *) SW_COLOR_CMYK_K, sizeof(double));
                } else {
                    s2 = c->set->paletteS_current[palette_index2];
                    i21 = c->set->palette1_current[palette_index2];
                    i22 = c->set->palette2_current[palette_index2];
                    i23 = c->set->palette3_current[palette_index2];
                    i24 = c->set->palette4_current[palette_index2];
                    a2 = c->set->paletteA_current[palette_index2];
                }
                // Convert both colors to RGB, so that they can be mixed in proportion to the weights w1 and w2
                if (s1 == SW_COLSPACE_RGB) {
                    r1 = i11;
                    g1 = i12;
                    b1 = i13;
                } else if (s1 == SW_COLSPACE_CMYK) pplcol_CMYKtoRGB(i11, i12, i13, i14, &r1, &g1, &b1);
                else pplcol_HSBtoRGB(i11, i12, i13, &r1, &g1, &b1);
                // Convert the second color to RGB
                if (s2 == SW_COLSPACE_RGB) {
                    r2 = i21;
                    g2 = i22;
                    b2 = i23;
                } else if (s2 == SW_COLSPACE_CMYK) pplcol_CMYKtoRGB(i21, i22, i23, i24, &r2, &g2, &b2);
                else pplcol_HSBtoRGB(i21, i22, i23, &r2, &g2, &b2);
                *outcol = 0;
                *outcolspace = SW_COLSPACE_CMYK;
                pplcol_RGBtoCMYK(r1 * w1 + r2 * w2, g1 * w1 + g2 * w2, b1 * w1 + b2 * w2, outcol1, outcol2, outcol3,
                                 outcol4);
                *outalpha = a1 * w1 + a2 * w2;
                if (USEcol != NULL) *USEcol = 0;
                if (USEcol1234 != NULL) *USEcol1234 = 1;
            }
            return 0;
        }
        case PPLOBJ_COL: // color specified as a color object
        {
            *outcol = (int) round(col->exponent[2]);
            *outcolspace = (int) round(col->exponent[0]);
            *outcol1 = col->exponent[8];
            *outcol2 = col->exponent[9];
            *outcol3 = col->exponent[10];
            *outcol4 = col->exponent[11];
            *outalpha = col->exponent[12];
            if (USEcol != NULL) *USEcol = (*outcol > 0);
            if (USEcol1234 != NULL) *USEcol1234 = (*outcol == 0);
            return 0;
        }
        case PPLOBJ_EXP: // color expressed as an expression via %C
        {
            // The caller must be able to accept an expression
            if (EXPoutcol == NULL) {
                if (errText != NULL)
                    ppl_snprintfTrunc(
                            errText, PPL_MSG_LENGTH,
                            "Colour specified as expression via %%C token, but no pointer given for output of this expression.");
                return 1;
            }
            // Release any expression previously held, and keep a reference to the new one, which the caller will
            // evaluate for each data point
            if (*EXPoutcol != NULL) {
                pplExpr_free(*EXPoutcol);
                *EXPoutcol = NULL;
            } // Release any expression previously held
            *EXPoutcol = (pplExpr *) col->auxil;
            (*EXPoutcol)->refCount++;
            if (USEcol != NULL) *USEcol = 0;
            if (USEcol1234 != NULL) *USEcol1234 = 0;
            return 0;
        }
        default: {
            if (errText != NULL)
                ppl_snprintfTrunc(errText, PPL_MSG_LENGTH, "Colour specified as wrong type of object (type %d).",
                                  col->objType);
            return 1;
        }
    }
    return 1;
}

//! ppl_colorAlphaPrint - Write the opacity of a color as the final argument of a call to rgb(), hsb() or cmyk(),
//! including the comma before it. Nothing is written if the color is opaque, as the argument is then unnecessary.
//! \param [in] c - The Pyxplot context
//! \param [in] alpha - The opacity of the color, from 0 (transparent) to 1 (opaque)
//! \param [out] out - Character buffer into which to write the argument
//! \param [in] outLen - The size of the buffer <out>

void ppl_colorAlphaPrint(ppl_context *c, const double alpha, char *out, const size_t outLen) {
    out[0] = '\0';
    if (alpha < 1) ppl_snprintfTrunc(out, outLen, ",%s", ppl_numericDisplayDefault(c, alpha, 0));
}
