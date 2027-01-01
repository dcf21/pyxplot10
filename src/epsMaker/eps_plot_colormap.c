// eps_plot_colormap.c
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
// Foundation; either version 3 of the License, or (at your option) any later
// version.
//
// You should have received a copy of the GNU General Public License along with
// Pyxplot; if not, write to the Free Software Foundation, Inc., 51 Franklin
// Street, Fifth Floor, Boston, MA  02110-1301, USA

// ----------------------------------------------------------------------------

// Draws the colormap plot style, and the color scales beside graphs which use it. Data on a regular grid are converted
// into a bitmap image, each pixel colored by the expression set with "set colmap", which is evaluated with the
// variables c1...c4 set to the values in the data's third and later columns, normalised to the range 0 to 1 unless "set
// crange ... norenormalise" is used; "set colmap ... mask" can make pixels transparent. The image is compressed and
// written into the postscript, on the back face of the cube in three-dimensional plots. A color scale, with its own
// axis of ticks, shows the mapping from c1 to color.

#define _PPL_EPS_PLOT_COLORMAP_C 1

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <zlib.h>
#include <gsl/gsl_math.h>

#include "coreUtils/memAlloc.h"
#include "userspace/stack.h"

#include "canvasItems.h"
#include "coreUtils/errorReport.h"
#include "expressions/traceback_fns.h"
#include "expressions/expEval.h"
#include "settings/colors.h"
#include "settings/axes_fns.h"
#include "settings/settings.h"
#include "settings/settingTypes.h"
#include "settings/withWords_fns.h"
#include "stringTools/asciidouble.h"
#include "userspace/contextVarDef.h"
#include "userspace/garbageCollector.h"
#include "userspace/unitsDisp.h"
#include "userspace/unitsArithmetic.h"
#include "userspace/pplObj_fns.h"

#include "epsMaker/canvasDraw.h"
#include "epsMaker/bmp_a85.h"
#include "epsMaker/bmp_optimise.h"
#include "epsMaker/eps_comm.h"
#include "epsMaker/eps_core.h"
#include "settings/epsColors.h"
#include "epsMaker/eps_image.h"
#include "epsMaker/eps_plot.h"
#include "epsMaker/eps_plot_axespaint.h"
#include "epsMaker/eps_plot_canvas.h"
#include "epsMaker/eps_plot_colormap.h"
#include "epsMaker/eps_plot_legend.h"
#include "epsMaker/eps_plot_ticking.h"
#include "epsMaker/eps_settings.h"
#include "epsMaker/eps_softmask.h"
#include "epsMaker/eps_style.h"

// Random shade of purple to use as mask color
#define TRANS_R 35
#define TRANS_G 2
#define TRANS_B 20

//! clipComponents - Clip the four components of a colour to the range 0 to 1
//! \param [in,out] comp - The components

static void clipComponents(double comp[4]) {
    for (int i = 0; i < 4; i++) comp[i] = (comp[i] < 0.0) ? 0.0 : ((comp[i] > 1.0) ? 1.0 : comp[i]);
}


//! eps_plot_colormap_findCRange - Find the range of one of the variables c1...c4 to be represented by a color scale,
//! from the user's settings where set, or else from the extremal values of the gridded data
//! \param [in] sg - The graph settings
//! \param [in] c - The number of the variable (0 for c1, up to 3 for c4); its values are in data column c+2
//! \param [in] blk - The block of gridded data
//! \param [in] Ncol - The number of real columns in the gridded data
//! \param [in] XSize - The horizontal size of the grid
//! \param [in] YSize - The vertical size of the grid
//! \param [out] CMin - The lower limit of the variable
//! \param [out] CMax - The upper limit of the variable
//! \param [out] CLog - Flag indicating whether the variable is on a logarithmic scale
//! \return One if a range was found, or zero if no data were present to set an automatic limit

int eps_plot_colormap_findCRange(const pplset_graph *sg, const int c, const dataBlock *blk, const int Ncol,
                                 const int XSize, const int YSize, double *CMin, double *CMax, unsigned char *CLog) {
    const unsigned char CMinAuto = (sg->Cminauto[c] == SW_BOOL_TRUE);
    const unsigned char CMaxAuto = (sg->Cmaxauto[c] == SW_BOOL_TRUE);
    unsigned char CMinSet = !CMinAuto, CMaxSet = !CMaxAuto;
    *CMin = sg->Cmin[c].real;
    *CMax = sg->Cmax[c].real;
    *CLog = (sg->Clog[c] == SW_BOOL_TRUE);

    // Find extremal values
    if (CMinAuto || CMaxAuto)
        for (int j = 0; j < YSize; j++)
            // Find the smallest and largest finite values, which must be positive on logarithmic scales
            for (int i = 0; i < XSize; i++) {
                const double val = blk->data_real[c + 2 + Ncol * (i + XSize * j)];
                if ((!gsl_finite(val)) || (*CLog && (val <= 0.0))) continue;
                // A new minimum
                if (CMinAuto && ((!CMinSet) || (*CMin > val))) {
                    *CMin = val;
                    CMinSet = 1;
                }
                // A new maximum
                if (CMaxAuto && ((!CMaxSet) || (*CMax < val))) {
                    *CMax = val;
                    CMaxSet = 1;
                }
            }

    // If log spacing, make sure range is strictly positive
    if (*CLog && (*CMin < 1e-200)) *CMin = 1e-200;
    if (*CLog && (*CMax < 1e-200)) *CMax = 1e-200;
    return CMinSet && CMaxSet;
}

//! eps_plot_colormap_orientation - Work out the position and orientation on the page of the grid onto which a
//! colormap or contourmap is resampled. On 3D graphs, this is the back face of the cuboid.
//! \param [in] sg - The graph settings
//! \param [in] ThreeDim - Flag indicating whether the graph is three-dimensional
//! \param [in] xn - The axis direction (0=x, 1=y, 2=z) onto which the first data column is plotted
//! \param [in] yn - The axis direction (0=x, 1=y, 2=z) onto which the second data column is plotted
//! \param [in] zn - The axis direction (0=x, 1=y, 2=z) onto which the third data column is plotted
//! \param [in] origin_x - The x coordinate of the bottom-left corner of the graph, in postscript points
//! \param [in] origin_y - The y coordinate of the bottom-left corner of the graph, in postscript points
//! \param [in] width - The width of the graph, in postscript points
//! \param [in] height - The height of the graph, in postscript points
//! \param [in] zdepth - The depth of the graph, in postscript points, for 3D plots
//! \param [out] xo - The x coordinate of the origin of the grid, in postscript points
//! \param [out] yo - The y coordinate of the origin of the grid, in postscript points
//! \param [out] Lx - The length of the grid's horizontal edge, in postscript points
//! \param [out] Ly - The length of the grid's vertical edge, in postscript points
//! \param [out] ThetaX - The direction of the grid's horizontal edge, in radians clockwise from vertical
//! \param [out] ThetaY - The direction of the grid's vertical edge, in radians clockwise from vertical

void eps_plot_colormap_orientation(pplset_graph *sg, const unsigned char ThreeDim, const int xn, const int yn,
                                   const int zn, const double origin_x, const double origin_y, const double width,
                                   const double height, const double zdepth, double *xo, double *yo, double *Lx,
                                   double *Ly, double *ThetaX, double *ThetaY) {
    if (!ThreeDim) {
        *xo = origin_x;
        *yo = origin_y;
        *Lx = width;
        *Ly = height;
        *ThetaX = M_PI / 2;
        *ThetaY = 0.0;
        // If the data are plotted against the y axis horizontally, swap the directions of the grid
        if (xn != 0) {
            const double t1 = *Lx, t2 = *ThetaX;
            *Lx = *Ly;
            *ThetaX = *ThetaY;
            *Ly = t1;
            *ThetaY = t2;
        }
        return;
    }

    // In 3D, find which of zap=0 or zap=1 represents the back of the cuboid
    double ap[3] = {0.5, 0.5, 0.0}, xtmp, ytmp, z0tmp, z1tmp;
    eps_plot_ThreeDimProject(ap[xn], ap[yn], ap[zn], sg, origin_x, origin_y, width, height, zdepth, &xtmp, &ytmp,
                             &z0tmp);
    ap[2] = 1.0;
    eps_plot_ThreeDimProject(ap[xn], ap[yn], ap[zn], sg, origin_x, origin_y, width, height, zdepth, &xtmp, &ytmp,
                             &z1tmp);
    ap[2] = (z1tmp > z0tmp) ? 1.0 : 0.0;

    // The origin of the grid is the corner of the back face where both axes are at their minimum
    ap[0] = ap[1] = 0.0;
    eps_plot_ThreeDimProject(ap[xn], ap[yn], ap[zn], sg, origin_x, origin_y, width, height, zdepth, xo, yo, &z0tmp);

    // The direction and length of the grid's horizontal edge
    ap[0] = 1.0;
    eps_plot_ThreeDimProject(ap[xn], ap[yn], ap[zn], sg, origin_x, origin_y, width, height, zdepth, &xtmp, &ytmp,
                             &z0tmp);
    *Lx = hypot(xtmp - *xo, ytmp - *yo);
    *ThetaX = atan2(xtmp - *xo, ytmp - *yo);
    if (!gsl_finite(*ThetaX)) *ThetaX = 0.0;

    // The direction and length of the grid's vertical edge
    ap[0] = 0.0;
    ap[1] = 1.0;
    eps_plot_ThreeDimProject(ap[xn], ap[yn], ap[zn], sg, origin_x, origin_y, width, height, zdepth, &xtmp, &ytmp,
                             &z0tmp);
    *Ly = hypot(xtmp - *xo, ytmp - *yo);
    *ThetaY = atan2(xtmp - *xo, ytmp - *yo);
    if (!gsl_finite(*ThetaY)) *ThetaY = 0.0;
}

//! graphExtent - Find the extent of a graph on the page. For 3D graphs, this is the box enclosing the projections
//! of the corners of the cube.
//! \param [in] x - The state of the EPS/PS rendering process for the canvas currently being drawn
//! \param [in] sg - The graph settings
//! \param [in] origin_x - The x coordinate of the bottom-left corner of the graph, in postscript points
//! \param [in] origin_y - The y coordinate of the bottom-left corner of the graph, in postscript points
//! \param [in] width - The width of the graph, in postscript points
//! \param [in] height - The height of the graph, in postscript points
//! \param [in] zdepth - The depth of the graph, in postscript points, for 3D plots
//! \param [out] xmin - The left edge of the graph, in postscript points
//! \param [out] xmax - The right edge of the graph, in postscript points
//! \param [out] ymin - The bottom edge of the graph, in postscript points
//! \param [out] ymax - The top edge of the graph, in postscript points

static void graphExtent(const EPSComm *x, pplset_graph *sg, const double origin_x, const double origin_y,
                        const double width, const double height, const double zdepth, double *xmin, double *xmax,
                        double *ymin, double *ymax) {
    if (!x->current->ThreeDim) {
        *xmin = origin_x;
        *xmax = origin_x + width;
        *ymin = origin_y;
        *ymax = origin_y + height;
        return;
    }
    *xmin = *xmax = origin_x;
    *ymin = *ymax = origin_y;
    for (int k = 0; k < 8; k++) {
        double x0, y0, z0;
        eps_plot_ThreeDimProject((k & 1), (k & 2) != 0, (k & 4) != 0, sg, origin_x, origin_y, width, height, zdepth,
                                 &x0, &y0, &z0);
        if (x0 < *xmin) *xmin = x0;
        if (x0 > *xmax) *xmax = x0;
        if (y0 < *ymin) *ymin = y0;
        if (y0 > *ymax) *ymax = y0;
    }
}

//! eps_plot_colormap_YieldText - Collect the text items which label the color scale of a colormap, so that they can be
//! typeset
//! \param [in] x - The state of the EPS/PS rendering process for the canvas currently being drawn
//! \param [in] data - The data being plotted as a colormap
//! \param [in] sg - The graph settings
//! \param [in] pd - The descriptor of the plot item

void eps_plot_colormap_YieldText(EPSComm *x, const dataTable *data, pplset_graph *sg, canvas_plotdesc *pd) {
    // Variables for finding the range of c1, and the size of the color scale
    const int XSize = pd->GridXSize;
    const int YSize = pd->GridYSize;
    double CMin, CMax;
    double height, zdepth;
    double xmin, xmax, ymin, ymax;
    unsigned char CLog;

    // Check that we have some data
    if ((data == NULL) || (data->Nrows < 1)) return; // No data present
    const int Ncol = data->Ncolumns_real;
    const dataBlock *blk = data->first;

    // Calculate positions of the four corners of graph
    const double origin_x = x->current->settings.OriginX.real * M_TO_PS;
    const double origin_y = x->current->settings.OriginY.real * M_TO_PS;
    const double width = x->current->settings.width.real * M_TO_PS;
    if (x->current->settings.AutoAspect == SW_ONOFF_ON) height = width * 2.0 / (1.0 + sqrt(5));
    else height = width * x->current->settings.aspect;
    if (x->current->settings.AutoZAspect == SW_ONOFF_ON) zdepth = width * 2.0 / (1.0 + sqrt(5));
    else zdepth = width * x->current->settings.zaspect;

    // Work out normalisation of variable c1
    if (!eps_plot_colormap_findCRange(sg, 0, blk, Ncol, XSize, YSize, &CMin, &CMax, &CLog)) return; // No data present

    // Estimate length of color key
    graphExtent(x, sg, origin_x, origin_y, width, height, zdepth, &xmin, &xmax, &ymin, &ymax);

    // The color scale runs along the side of the graph it is on, and its ticks are spaced as for an axis of that length
    const unsigned char horizontal = ((sg->ColKeyPos == SW_COLKEYPOS_T) || (sg->ColKeyPos == SW_COLKEYPOS_B));
    const double PhysicalLength = fabs(horizontal ? (xmax - xmin) : (ymax - ymin)) / M_TO_PS;
    const double PhysicalLengthMinor = PhysicalLength / 0.004;
    const double PhysicalLengthMajor = PhysicalLength / (horizontal ? 0.025 : 0.015);

    // Set up axis object
    pd->C1Axis = x->c->set->axis_default;
    pd->C1Axis.label = sg->c1label;
    pd->C1Axis.LabelRotate = sg->c1LabelRotate;
    pd->C1Axis.format = sg->c1formatset ? sg->c1format : NULL;
    pd->C1Axis.tics = sg->ticsC;
    pd->C1Axis.ticsM = sg->ticsCM;
    pd->C1Axis.TickLabelRotation = sg->c1TickLabelRotation;
    pd->C1Axis.TickLabelRotate = sg->c1TickLabelRotate;
    pd->C1Axis.enabled = pd->C1Axis.FinalActive = pd->C1Axis.RangeFinalised = 1;
    pd->C1Axis.TickListFinalised = 0;
    pd->C1Axis.topbottom = (sg->ColKeyPos == SW_COLKEYPOS_T) || (sg->ColKeyPos == SW_COLKEYPOS_R);
    pd->C1Axis.log = pd->C1Axis.LogFinal = CLog ? SW_BOOL_TRUE : SW_BOOL_FALSE;
    pd->C1Axis.MinSet = pd->C1Axis.MaxSet = SW_BOOL_TRUE;
    pd->C1Axis.HardMinSet = pd->C1Axis.HardMaxSet = 1;
    pd->C1Axis.min = pd->C1Axis.MinFinal = pd->C1Axis.HardMin = CMin;
    pd->C1Axis.max = pd->C1Axis.MaxFinal = pd->C1Axis.HardMax = CMax;
    pplaxis_setDataUnit(&pd->C1Axis, &data->firstEntries[2]);
    pd->C1Axis.HardUnitSet = 1;
    pd->C1Axis.HardUnit = pd->C1Axis.unit = pd->C1Axis.DataUnit;
    pd->C1Axis.AxisValueTurnings = 0;
    pd->C1Axis.AxisLinearInterpolation = NULL;
    pd->C1Axis.CrossedAtZero = 0;
    pd->C1Axis.MinUsedSet = pd->C1Axis.MaxUsedSet = 0;
    pd->C1Axis.MinUsed = pd->C1Axis.MaxUsed = 0.0;
    pd->C1Axis.HardAutoMinSet = pd->C1Axis.HardAutoMaxSet = 0;
    pd->C1Axis.Mode0BackPropagated = 0;
    pd->C1Axis.OrdinateRasterLen = 0;
    pd->C1Axis.OrdinateRaster = NULL;
    pd->C1Axis.FinalAxisLabel = NULL;
    pd->C1Axis.PhysicalLengthMajor = PhysicalLengthMajor;
    pd->C1Axis.PhysicalLengthMinor = PhysicalLengthMinor;
    pd->C1Axis.xyz = 3;
    pd->C1Axis.axis_n = 1;
    pd->C1Axis.canvas_id = x->current->id;

    // Make tick labels along this axis
    eps_plot_ticking(x, &pd->C1Axis, SW_AXISUNITSTY_RATIO, NULL);

    // Submit axis labels for color key
    pd->C1Axis.FirstTextID = x->NTextItems;
    if (pd->C1Axis.TickListStrings != NULL)
        for (int l = 0; pd->C1Axis.TickListStrings[l] != NULL; l++) {
            if (eps_yieldTextItem(x, pd->C1Axis.TickListStrings[l])) return;
        }
    if (eps_yieldTextItem(x, pd->C1Axis.FinalAxisLabel)) return;

    // If we have three columns of data, consider drawing a color scale bar
    if ((Ncol == 3) && (sg->ColKey == SW_ONOFF_ON)) {
        pd->CRangeDisplay = 1;
        pd->CMinFinal = CMin;
        pd->CMaxFinal = CMax;
        pd->CRangeUnit = data->firstEntries[2];
    }

    // Done
    return;
}

//! hsbToRgb - Convert the components of a colour from HSB to RGB
//! \param [in,out] comp - The components of the colour, each in the range 0 to 1

static void hsbToRgb(double comp[4]) {
    // Convert hue, saturation and brightness to red, green and blue
    double h2;
    clipComponents(comp);
    const double ch = comp[1] * comp[2]; // Chroma
    const int h2i = (int) (h2 = comp[0] * 6); // Sextant of the colour wheel
    const double xc = ch * (1.0 - fabs(fmod(h2, 2) - 1.0));
    const double m = comp[2] - ch;
    // Each sixth of the color wheel blends two primary colors
    switch (h2i) {
        case 0:
            comp[0] = ch;
            comp[1] = xc;
            comp[2] = 0;
            break;
        case 1:
            comp[0] = xc;
            comp[1] = ch;
            comp[2] = 0;
            break;
        case 2:
            comp[0] = 0;
            comp[1] = ch;
            comp[2] = xc;
            break;
        case 3:
            comp[0] = 0;
            comp[1] = xc;
            comp[2] = ch;
            break;
        case 4:
            comp[0] = xc;
            comp[1] = 0;
            comp[2] = ch;
            break;
        case 5:
        case 6: // case 6 is for hue=1.0 only
            comp[0] = ch;
            comp[1] = 0;
            comp[2] = xc;
            break;
        default:
            comp[0] = 0;
            comp[1] = 0;
            comp[2] = 0;
            break;
    }
    comp[0] += m;
    comp[1] += m;
    comp[2] += m;
}

//! colormapPixel - Work out the colour of one pixel of a colormap, from the colour expression and mask expression of
//! the graph, which are evaluated with the variables c1...c4 set to the data at the pixel. Masked pixels, and those
//! whose colour is not finite, are given the reserved colour (TRANS_R, TRANS_G, TRANS_B) which is made transparent.
//! \param [in] x - The state of the EPS/PS rendering process for the canvas currently being drawn
//! \param [in] sg - The graph settings, which contain the colour and mask expressions
//! \param [in] C1Var - The variable c1, used as a greyscale value if there is no colour expression
//! \param [out] rgb - Set to the red, green and blue components of the pixel
//! \param [out] opacity - Set to the opacity of the pixel, unless it is given the reserved colour; 0=transparent;
//! 255=opaque
//! \param [out] msg - Buffer into which to write error messages
//! \param [in] msgLen - The size of the buffer <msg>
//! \return Zero on success, or nonzero if an error was reported

static int colormapPixel(EPSComm *x, const pplset_graph *sg, const pplObj *C1Var, unsigned char rgb[3],
                         unsigned char *opacity, char *msg, const size_t msgLen) {
    int colspace;
    double alpha = 1; // The opacity of the colour, between 0 and 1
    double comp[4] = {0, 0, 0, 0};
    const int stkLevelOld = x->c->stackPtr; // Stack: note its level, so that results of evaluation can be discarded

    // Default to the transparent colour, used if the pixel is masked or has no finite colour
    rgb[0] = TRANS_R;
    rgb[1] = TRANS_G;
    rgb[2] = TRANS_B;
    *opacity = 255;

    // Check if mask criterion is satisfied
    if (sg->MaskExpr != NULL) {
        int lOP;
        const pplObj *v = ppl_expEval(x->c, (pplExpr *) sg->MaskExpr, &lOP, 1, x->iterDepth + 1); // Stack: push result
        // Report a failure to evaluate the mask expression
        if (x->c->errStat.status) {
            ppl_snprintfTrunc(msg, msgLen, "Could not evaluate mask expression <%s>.",
                              ((pplExpr *) sg->MaskExpr)->ascii);
            ppl_error(&x->c->errcontext, ERR_NUMERICAL, -1, -1, msg);
            ppl_tbWrite(x->c);
            ppl_tbClear(x->c);
            ppl_stackClean(x->c, stkLevelOld); // Stack: discard anything left by the failed evaluation
            return 1;
        }
        // Masked pixels are transparent
        if (v->real == 0) {
            ppl_stackClean(x->c, stkLevelOld); // Stack: discard the result of the mask expression
            return 0;
        }
    }

    // Compute RGB, HSB or CMYK components
    if (sg->ColMapExpr == NULL) {
        colspace = SW_COLSPACE_RGB;
        comp[0] = comp[1] = comp[2] = C1Var->real;
    } else {
        int lOP, outcol;
        unsigned char d1, d2;
        const pplObj *v = ppl_expEval(x->c, (pplExpr *) sg->ColMapExpr, &lOP, 1, x->iterDepth + 1); // Stack: push
        // Report a failure to evaluate the color expression
        if (x->c->errStat.status) {
            ppl_snprintfTrunc(msg, msgLen, "Could not evaluate color expression <%s>.",
                              ((pplExpr *) sg->ColMapExpr)->ascii);
            ppl_error(&x->c->errcontext, ERR_NUMERICAL, -1, -1, msg);
            ppl_tbWrite(x->c);
            ppl_tbClear(x->c);
            ppl_stackClean(x->c, stkLevelOld); // Stack: discard anything left by the failed evaluation
            return 1;
        }
        lOP = ppl_colorFromObj(x->c, v, &outcol, &colspace, NULL, comp, comp + 1, comp + 2, comp + 3, &alpha,
                               &d1, &d2, msg);
        // Report an expression which does not return a color
        if (lOP) {
            ppl_error(&x->c->errcontext, ERR_NUMERICAL, -1, -1, msg);
            ppl_stackClean(x->c, stkLevelOld); // Stack: discard anything left by the failed evaluation
            return 1;
        }
        // Named colors are converted to CMYK components
        if (outcol != 0) {
            colspace = SW_COLSPACE_CMYK;
            comp[0] = *(double *) ppl_fetchSettingName(&x->c->errcontext, outcol, SW_COLOR_INT,
                                                       (void *) SW_COLOR_CMYK_C, sizeof(double));
            comp[1] = *(double *) ppl_fetchSettingName(&x->c->errcontext, outcol, SW_COLOR_INT,
                                                       (void *) SW_COLOR_CMYK_M, sizeof(double));
            comp[2] = *(double *) ppl_fetchSettingName(&x->c->errcontext, outcol, SW_COLOR_INT,
                                                       (void *) SW_COLOR_CMYK_Y, sizeof(double));
            comp[3] = *(double *) ppl_fetchSettingName(&x->c->errcontext, outcol, SW_COLOR_INT,
                                                       (void *) SW_COLOR_CMYK_K, sizeof(double));
        }
        // Pixels with non-finite components are transparent
        if ((!gsl_finite(comp[0])) || (!gsl_finite(comp[1])) || (!gsl_finite(comp[2])) || (!gsl_finite(comp[3]))) {
            ppl_stackClean(x->c, stkLevelOld); // Stack: discard the result of the colour expression
            return 0;
        }
    }

    // Convert to RGB
    switch (colspace) {
        case SW_COLSPACE_RGB: // Convert RGB --> RGB
            break;
        case SW_COLSPACE_HSB: // Convert HSB --> RGB
            hsbToRgb(comp);
            break;
        case SW_COLSPACE_CMYK: // Convert CMYK --> RGB
            comp[0] = 1.0 - (comp[0] + comp[3]);
            comp[1] = 1.0 - (comp[1] + comp[3]);
            comp[2] = 1.0 - (comp[2] + comp[3]);
            break;
        default: // Unknown color space
            comp[0] = comp[1] = comp[2] = 0.0;
            break;
    }
    clipComponents(comp);

    // Store RGB components, avoiding the colour reserved for transparent pixels
    rgb[0] = (unsigned char) floor(comp[0] * 255.99);
    rgb[1] = (unsigned char) floor(comp[1] * 255.99);
    rgb[2] = (unsigned char) floor(comp[2] * 255.99);
    if ((rgb[0] == TRANS_R) && (rgb[1] == TRANS_G) && (rgb[2] == TRANS_B)) rgb[2]++;
    if (alpha < 1) *opacity = (unsigned char) floor(alpha * 255.99);
    ppl_stackClean(x->c, stkLevelOld); // Stack: discard the result of the colour expression
    return 0;
}

//! separateAlpha - Prepare the bitmap image of a colormap to be written with an alpha channel, if any of its pixels are
//! partially transparent. Otherwise, discard its alpha channel.
//! \param [in] x - The state of the EPS/PS rendering process for the canvas currently being drawn
//! \param [in,out] img - The bitmap image
//! \return Zero on success, or one if memory allocation failed

static int separateAlpha(EPSComm *x, bitmap_data *img) {
    const long Npixels = ((long) img->width) * img->height;
    long i;
    for (i = 0; (i < Npixels) && (img->alpha[i] == 255); i++);
    // Every pixel is opaque, or has the reserved colour which is made transparent
    if (i == Npixels) {
        img->alpha = NULL;
        return 0;
    }

    // Keep a copy of the colours before they are blended
    img->unblended = (unsigned char *) ppl_memAlloc(3 * Npixels);
    // Failure to allocate memory is reported as an error
    if (img->unblended == NULL) {
        ppl_error(&x->c->errcontext, ERR_MEMORY, -1, -1, "Out of memory");
        img->alpha = NULL;
        return 1;
    }
    memcpy(img->unblended, img->data, 3 * Npixels);
    img->unblendedColour = BMP_COLOUR_RGB;

    // Pixels with the reserved colour are completely transparent; blend the others with a white background
    for (i = 0; i < Npixels; i++) {
        unsigned char *const rgb = img->data + 3 * i;
        if ((rgb[0] == TRANS_R) && (rgb[1] == TRANS_G) && (rgb[2] == TRANS_B)) img->alpha[i] = 0;
        for (int j = 0; j < 3; j++) rgb[j] = (rgb[j] * img->alpha[i] + 255 * (255 - img->alpha[i]) + 127) / 255;
    }
    img->trans = NULL; // The alpha channel replaces the reserved colour
    return 0;
}

//! compressPostscriptImage - Prepare the bitmap image of a colormap for writing to postscript, converting it to a
//! paletted or greyscale image if possible, and compressing it with zlib if requested
//! \param [in] x - The state of the EPS/PS rendering process for the canvas currently being drawn
//! \param [in,out] img - The bitmap image

static void compressPostscriptImage(EPSComm *x, bitmap_data *img) {
    // If memory runs out, write the image as it is
    if (separateAlpha(x, img)) {
        img->TargetCompression = BMP_ENCODING_NULL;
        return;
    }

    // Consider converting RGB data into a paletted image
    if ((img->depth == 24) && (img->type == BMP_COLOUR_BMP))
        ppl_bmp_colour_count(&x->c->errcontext, img); // Check full color image to ensure more than 256 colors
    if ((img->depth == 8) && (img->type == BMP_COLOUR_PALETTE))
        ppl_bmp_grey_check(&x->c->errcontext, img); // Check paletted images for greyscale conversion
    if ((img->type == BMP_COLOUR_PALETTE) && (img->pal_len <= 16) && (img->depth == 8))
        ppl_bmp_compact(&x->c->errcontext, img); // Compact images with few palette entries

    // Apply compression to image data
    if ((img->alpha != NULL) || (img->TargetCompression != BMP_ENCODING_FLATE)) return;

    uLongf zlen = img->data_len * 1.01 + 12; // Nasty guess at size of buffer needed // Length of buffer passed to zlib
    unsigned char *imagez = (unsigned char *) ppl_memAlloc(zlen);
    // Failure to allocate memory is reported as an error
    if (imagez == NULL) {
        ppl_error(&x->c->errcontext, ERR_MEMORY, -1, -1, "Out of memory (m).");
        img->TargetCompression = BMP_ENCODING_NULL;
        return;
    }
    if (DEBUG) { ppl_log(&x->c->errcontext, "Calling zlib to compress image data."); }
    const int status = compress2(imagez, &zlen, img->data, img->data_len, 9); // Call zlib to do deflation

    // If zlib fails, write the image uncompressed
    if (status != 0) {
        // Log the error in debugging mode
        if (DEBUG) {
            char msg[PPL_MSG_LENGTH];
            ppl_snprintfTrunc(msg, sizeof(msg), "zlib returned error code %d\n", status);
            ppl_log(&x->c->errcontext, msg);
        }
        img->TargetCompression = BMP_ENCODING_NULL; // Give up trying to compress data
        return;
    }
    // Log the compression achieved in debugging mode
    if (DEBUG) {
        char msg[PPL_MSG_LENGTH];
        ppl_snprintfTrunc(msg, sizeof(msg),
                          "zlib has completed compression. Before flate: %ld bytes. After flate: %ld bytes.",
                          img->data_len, (long) zlen);
        ppl_log(&x->c->errcontext, msg);
    }
    // If compression made the image bigger, write it uncompressed
    if (zlen >= img->data_len) {
        // Log this in debugging mode
        if (DEBUG) {
            ppl_log(&x->c->errcontext,
                    "Using original uncompressed data since zlib made it bigger than it was to start with.");
        }
        img->TargetCompression = BMP_ENCODING_NULL; // Give up trying to compress data; result was larger than original
        return;
    }
    img->data = imagez; // Replace old data with new compressed data
    img->data_len = zlen;
}

//! writePostscriptImage - Write the bitmap image of a colormap to the postscript output
//! \param [in] x - The state of the EPS/PS rendering process for the canvas currently being drawn
//! \param [in] img - The bitmap image

static void writePostscriptImage(EPSComm *x, bitmap_data *img) {
    // Colormaps are opaque, unless they have an alpha channel
    eps_core_resetAlpha(x);
    if (img->alpha != NULL) {
        eps_softmask_writeImage(x, img, 0);
        return;
    }

    if (img->colour == BMP_COLOUR_RGB) fprintf(x->epsbuffer, "/DeviceRGB setcolorspace\n"); // RGB palette
    else if (img->colour == BMP_COLOUR_GREY) fprintf(x->epsbuffer, "/DeviceGray setcolorspace\n"); // Greyscale
    // A paletted image's palette is written as part of the color space
    else if (img->colour == BMP_COLOUR_PALETTE) {
        // Indexed palette
        fprintf(x->epsbuffer, "[/Indexed /DeviceRGB %d <~\n", img->pal_len - 1);
        ppl_bmp_A85(&x->c->errcontext, x->epsbuffer, img->palette, 3 * img->pal_len);
        fprintf(x->epsbuffer, "] setcolorspace\n\n");
    }

    // Write the image dictionary; type 4 images have a mask color for transparency
    fprintf(x->epsbuffer, "<<\n /ImageType %d\n /Width %d\n /Height %d\n /ImageMatrix [%d 0 0 %d 0 %d]\n",
            (img->trans == NULL) ? 1 : 4, img->width, img->height, img->width, -img->height, img->height);
    // Image data is stored in currentfile, but need to apply filters to decode it
    fprintf(x->epsbuffer, " /DataSource currentfile /ASCII85Decode filter");
    if (img->TargetCompression == BMP_ENCODING_FLATE) fprintf(x->epsbuffer, " /FlateDecode filter");
    fprintf(x->epsbuffer, "\n /BitsPerComponent %d\n /Decode [0 %d%s]\n",
            (img->colour == BMP_COLOUR_RGB) ? (img->depth / 3) : (img->depth),
            (img->type == BMP_COLOUR_PALETTE) ? ((1 << img->depth) - 1) : 1,
            (img->colour == BMP_COLOUR_RGB) ? " 0 1 0 1" : "");
    // The transparent color
    if (img->trans != NULL) {
        fprintf(x->epsbuffer, " /MaskColor [");
        if (img->colour == BMP_COLOUR_RGB)
            fprintf(x->epsbuffer, "%d %d %d]\n", (int) img->trans[0], (int) img->trans[1], (int) img->trans[2]);
        else fprintf(x->epsbuffer, "%d]\n", (int) img->trans[0]);
    }
    fprintf(x->epsbuffer, ">> image\n");
    ppl_bmp_A85(&x->c->errcontext, x->epsbuffer, img->data, img->data_len);
}

//! restoreColorVars - Restore the user's variables c1...c4, after a colormap has finished using them
//! \param [in] x - The state of the EPS/PS rendering process for the canvas currently being drawn
//! \param [in] CDummy - The values of c1...c4 saved by ppl_contextGetVarPointer()

static void restoreColorVars(EPSComm *x, pplObj *CDummy) {
    // Restore each variable
    for (int i = 0; i < 4; i++) {
        char v[3] = {'c', '1' + i, '\0'};
        ppl_contextRestoreVarPointer(x->c, v, CDummy + i);
    }
}
//! eps_plot_colormap - Render a dataset as a colormap, by resampling it onto a regular grid and writing it as a bitmap
//! image
//! \param [in] x - The state of the EPS/PS rendering process for the canvas currently being drawn
//! \param [in] data - The data to plot
//! \param [in] ThreeDim - Flag indicating whether the graph is three-dimensional
//! \param [in] xn - The axis direction (0=x, 1=y, 2=z) onto which the first data column is plotted
//! \param [in] yn - The axis direction (0=x, 1=y, 2=z) onto which the second data column is plotted
//! \param [in] zn - The axis direction (0=x, 1=y, 2=z) onto which the third data column is plotted
//! \param [in] sg - The graph settings
//! \param [in] pd - The descriptor of the plot item being drawn
//! \param [in] pdn - The number of the plot item being drawn within the graph
//! \param [in] origin_x - The x coordinate of the bottom-left corner of the graph, in postscript points
//! \param [in] origin_y - The y coordinate of the bottom-left corner of the graph, in postscript points
//! \param [in] width - The width of the graph, in postscript points
//! \param [in] height - The height of the graph, in postscript points
//! \param [in] zdepth - The depth of the graph, in postscript points, for 3D plots
//! \return Zero on success, or one on failure

int eps_plot_colormap(EPSComm *x, dataTable *data, const unsigned char ThreeDim, const int xn, const int yn,
                      const int zn, pplset_graph *sg, canvas_plotdesc *pd, const int pdn, const double origin_x,
                      const double origin_y, const double width, const double height, const double zdepth) {
    char msg[PPL_MSG_LENGTH];
    const int XSize = pd->GridXSize;
    const int YSize = pd->GridYSize;
    int j, c, NcolsData;
    long p;
    double xo, yo, Lx, Ly, ThetaX, ThetaY, CMin[4], CMax[4];
    pplObj *CVar[4], CDummy[4];
    unsigned char CMinAuto[4], CMaxAuto[4], CLog[4];
    unsigned char transparent[3] = {TRANS_R, TRANS_G, TRANS_B};
    bitmap_data img;

    if ((data == NULL) || (data->Nrows < 1)) return 0; // No data present
    const int Ncol_real = data->Ncolumns_real;
    const int Ncol_obj = data->Ncolumns_obj;
    if (eps_plot_WithWordsCheckUsingItemsDimLess(x->c, &pd->ww_final, data->firstEntries, Ncol_real, Ncol_obj,
                                                 &NcolsData))
        return 1;
    const dataBlock *blk = data->first;

    // A buffer for error messages
    const char *errtext = ppl_memAlloc(LSTR_LENGTH);
    // Failure to allocate memory is reported as an error
    if (errtext == NULL) {
        ppl_error(&x->c->errcontext, ERR_MEMORY, -1, -1, "Out of memory (k).");
        return 1;
    }

    // Work out orientation of the grid on the page
    eps_plot_colormap_orientation(sg, ThreeDim, xn, yn, zn, origin_x, origin_y, width, height, zdepth, &xo, &yo, &Lx,
                                  &Ly, &ThetaX, &ThetaY);

    // Update bounding box
    eps_core_BoundingBox(x, xo, yo, 0);
    eps_core_BoundingBox(x, xo + Lx * sin(ThetaX), yo + Lx * cos(ThetaX), 0);
    eps_core_BoundingBox(x, xo + Ly * sin(ThetaY), yo + Ly * cos(ThetaY), 0);
    eps_core_BoundingBox(x, xo + Lx * sin(ThetaX) + Ly * sin(ThetaY), yo + Lx * cos(ThetaX) + Ly * cos(ThetaY), 0);

    // Populate bitmap image decriptor
    img.type = BMP_COLOUR_BMP;
    img.colour = BMP_COLOUR_RGB;
    img.pal_len = 0;
    img.palette = NULL;
    img.trans = transparent;
    img.alpha = (unsigned char *) ppl_memAlloc(XSize * YSize);
    img.unblended = NULL;
    img.height = YSize;
    img.width = XSize;
    img.depth = 24;
    img.data_len = 3 * XSize * YSize;
    img.TargetCompression = BMP_ENCODING_FLATE;
    img.data = (unsigned char *) ppl_memAlloc(3 * XSize * YSize);
    // Failure to allocate memory is reported as an error
    if ((img.data == NULL) || (img.alpha == NULL)) {
        ppl_error(&x->c->errcontext, ERR_MEMORY, -1, -1, "Out of memory (l).");
        return 1;
    }

    // Get pointer to variable c in the user's variable space
    for (int i = 0; i < 4; i++) {
        char v[3] = {'c', '1' + i, '\0'};
        ppl_contextGetVarPointer(x->c, v, CVar + i, CDummy + i);
        // Without renormalisation, c1...c4 take the units of their columns; otherwise they are dimensionless
        if ((i < NcolsData - 2) && (sg->Crenorm[i] == SW_BOOL_FALSE)) {
            *CVar[i] = data->firstEntries[i + 2];
            CVar[i]->flagComplex = 0;
            CVar[i]->imag = 0.0;
        } else
            pplObjNum(CVar[i], 0, 0,
                      0); // c1...c4 are dimensionless numbers in range 0-1, regardless of units of input data
    }

    // Work out normalisation of variables c1...c4
    for (c = 0; ((c < 4) && (c < NcolsData - 2)); c++) {
        const int found = eps_plot_colormap_findCRange(sg, c, blk, Ncol_real, XSize, YSize, &CMin[c], &CMax[c],
                                                       &CLog[c]);
        CMinAuto[c] = (sg->Cminauto[c] == SW_BOOL_TRUE);
        CMaxAuto[c] = (sg->Cmaxauto[c] == SW_BOOL_TRUE);

        // Reverse range of color scale if requested
        if (sg->Creverse[c] == SW_BOOL_TRUE) {
            const double td = CMin[c];
            const unsigned char tc = CMinAuto[c];
            CMinAuto[c] = CMaxAuto[c];
            CMin[c] = CMax[c];
            CMaxAuto[c] = tc;
            CMax[c] = td;
        }

        // If no data present, stop now
        if (!found) {
            ppl_snprintfTrunc(msg, sizeof(msg), "No data supplied to determine range for variable c%d", c + 1);
            ppl_log(&x->c->errcontext, msg);
            // Restore the variables c1...c4 before giving up
            for (int i = 0; i < 4; i++) {
                char v[3] = {'c', '1' + i, '\0'};
                ppl_contextRestoreVarPointer(x->c, v, CDummy + i);
            }
            return 0;
        }

        // Output result to debugging output
        if (DEBUG) {
            const int SF = x->c->set->term_current.SignificantFigures;
            ppl_snprintfTrunc(msg, sizeof(msg), "Range for variable c%d is [%s:%s]", c + 1,
                              ppl_numericDisplay(CMin[c], x->c->numdispBuff[0], SF, 0),
                              ppl_numericDisplay(CMax[c], x->c->numdispBuff[1], SF, 0));
            ppl_log(&x->c->errcontext, msg);
        }
    }
    const int cmax = c - 1;

    // Check that variables c1...c4 has appropriate units
    for (c = 0; c <= cmax; c++)
        if (((!CMinAuto[c]) || (!CMaxAuto[c])) &&
            (!ppl_unitsDimEqual(CVar[c], (sg->Cminauto[c] == SW_BOOL_TRUE) ? (&sg->Cmax[c]) : (&sg->Cmin[c])))) {
            ppl_snprintfTrunc(
                    msg, sizeof(msg),
                    "Column %d of data supplied to the colormap plot style has conflicting units with those set in the 'set crange' command. The former has units of <%s> whilst the latter has units of <%s>.",
                    c + 3, ppl_printUnit(x->c, CVar[c], NULL, NULL, 0, 1, 0),
                    ppl_printUnit(x->c, (sg->Cminauto[c] == SW_BOOL_TRUE) ? (&sg->Cmax[c]) : (&sg->Cmin[c]), NULL, NULL,
                                  1, 1, 0));
            ppl_error(&x->c->errcontext, ERR_NUMERICAL, -1, -1, msg);
            restoreColorVars(x, CDummy);
            return 1;
        }

    // Populate bitmap data array
    for (p = 0, j = YSize - 1; j >= 0; j--) // Postscript images are top-first. Data block is bottom-first.
        // Color each pixel of each row, starting from the top row, as postscript images are stored from the top down
        for (int i = 0; i < XSize; i++) {
            // Set values of c1...c4
            for (c = 0; c < 4; c++)
                // Set c1...c4 to the values in this pixel, normalised unless renormalisation is off; unused variables
                // keep their old values
                if (c > cmax) /* No c<c> */ {
                    *CVar[c] = CDummy[c];
                } else if (sg->Crenorm[c] == SW_BOOL_FALSE) {
                    CVar[c]->real = blk->data_real[c + 2 + Ncol_real * (i + XSize * j)];
                } // No renormalisation
                // A range of zero width maps every finite value to the middle of the scale
                else if (CMax[c] == CMin[c]) /* Ooops */ {
                    CVar[c]->real = (gsl_finite(blk->data_real[c + 2 + Ncol_real * (i + XSize * j)])) ? 0.5 : (GSL_NAN);
                } else if (!CLog[c]) /* Linear */ {
                    CVar[c]->real =
                            (blk->data_real[c + 2 + Ncol_real * (i + XSize * j)] - CMin[c]) / (CMax[c] - CMin[c]);
                } else /* Logarithmic */ {
                    CVar[c]->real =
                            log(blk->data_real[c + 2 + Ncol_real * (i + XSize * j)] / CMin[c]) / log(CMax[c] / CMin[c]);
                }

            // Color the pixel
            const pplObj *C1Var = CVar[0];
            if (colormapPixel(x, sg, C1Var, img.data + p, img.alpha + p / 3, msg, sizeof(msg))) {
                restoreColorVars(x, CDummy);
                return 1;
            }
            p += 3;
        }

    // Restore variables c1...c4 in the user's variable space
    for (int i = 0; i < 4; i++) {
        char v[3] = {'c', '1' + i, '\0'};
        ppl_contextRestoreVarPointer(x->c, v, CDummy + i);
    }

#ifdef FLATE_DISABLE
    if (img.TargetCompression == BMP_ENCODING_FLATE) img.TargetCompression = BMP_ENCODING_NULL;
#endif
    compressPostscriptImage(x, &img);

    // Write out postscript image
    fprintf(x->epsbuffer, "gsave\n");
    fprintf(x->epsbuffer, "[ %.2f %.2f %.2f %.2f %.2f %.2f ] concat\n", Lx * sin(ThetaX), Lx * cos(ThetaX),
            Ly * sin(ThetaY), Ly * cos(ThetaY), xo, yo);

    // Write the image, transformed onto its place on the page
    writePostscriptImage(x, &img);
    fprintf(x->epsbuffer, "grestore\n");
    return 0;
}

//! eps_plot_colormap_DrawScales - Draw the color scales which accompany any colormaps on a graph
//! \param [in] x - The state of the EPS/PS rendering process for the canvas currently being drawn
//! \param [in] origin_x - The x coordinate of the bottom-left corner of the graph, in postscript points
//! \param [in] origin_y - The y coordinate of the bottom-left corner of the graph, in postscript points
//! \param [in] width - The width of the graph, in postscript points
//! \param [in] height - The height of the graph, in postscript points
//! \param [in] zdepth - The depth of the graph, in postscript points, for 3D plots
//! \return Zero on success, or one on failure

int eps_plot_colormap_DrawScales(EPSComm *x, const double origin_x, const double origin_y, const double width,
                                 const double height, const double zdepth) {
    char msg[PPL_MSG_LENGTH];
    int j;
    long p;
    double xmin, xmax, ymin, ymax;
    pplset_graph *sg = &x->current->settings;
    withWords ww;

    // A buffer for error messages
    const char *errtext = ppl_memAlloc(LSTR_LENGTH);
    // Failure to allocate memory is reported as an error
    if (errtext == NULL) {
        ppl_error(&x->c->errcontext, ERR_MEMORY, -1, -1, "Out of memory (n).");
        return 1;
    }

    // Set color and line width for painting axes
    eps_plot_setAxesStyle(x, &ww);
    if (!eps_core_isVisible(x)) return 0;

    // Find extrema of box filled by graph canvas
    graphExtent(x, sg, origin_x, origin_y, width, height, zdepth, &xmin, &xmax, &ymin, &ymax);

    // Loop over all datasets
    canvas_plotdesc *pd = x->current->plotitems;
    int k = 0;
    while (pd != NULL) // loop over all datasets
    {
        const dataTable *data = x->current->plotdata[k];
        // Draw a color scale for each dataset which has one
        if (pd->CRangeDisplay) {
            const double XSize = 1024, YSize = 1; // Dimensions of bitmap image
            unsigned char transparent[3] = {TRANS_R, TRANS_G, TRANS_B};
            char v[3] = "c1";
            double x1, y1, x2, y2, x3, y3, x4, y4, theta, dummy;
            double Lx, Ly, ThetaX, ThetaY;
            const double MARGIN = EPS_COLORSCALE_MARGIN * M_TO_PS;
            const double WIDTH = EPS_COLORSCALE_WIDTH * M_TO_PS;
            const unsigned char Lr = (sg->ColKeyPos == SW_COLKEYPOS_B) || (sg->ColKeyPos == SW_COLKEYPOS_R);
            bitmap_data img;
            pplObj *CVar = NULL, CDummy;

            // The scale's inner edge runs along the side of the graph it is on, beyond the axes there
            if (sg->ColKeyPos == SW_COLKEYPOS_T) {
                x1 = xmin;
                x2 = xmax;
                y1 = y2 = x->current->PlotTopMargin + MARGIN;
            } else if (sg->ColKeyPos == SW_COLKEYPOS_B) {
                x1 = xmin;
                x2 = xmax;
                y1 = y2 = x->current->PlotBottomMargin - MARGIN;
            } else if (sg->ColKeyPos == SW_COLKEYPOS_L) {
                y1 = ymin;
                y2 = ymax;
                x1 = x2 = x->current->PlotLeftMargin - MARGIN;
            } else if (sg->ColKeyPos == SW_COLKEYPOS_R) {
                y1 = ymin;
                y2 = ymax;
                x1 = x2 = x->current->PlotRightMargin + MARGIN;
            } else {
                goto nextDataset; // An unrecognised position: draw no scale
            }

            // Its outer edge is a fixed width further out
            if (sg->ColKeyPos == SW_COLKEYPOS_T) {
                x3 = x1;
                x4 = x2;
                y3 = y4 = y1 + WIDTH;
            } else if (sg->ColKeyPos == SW_COLKEYPOS_B) {
                x3 = x1;
                x4 = x2;
                y3 = y4 = y1 - WIDTH;
            } else if (sg->ColKeyPos == SW_COLKEYPOS_L) {
                y3 = y1;
                y4 = y2;
                x3 = x4 = x1 - WIDTH;
            } else if (sg->ColKeyPos == SW_COLKEYPOS_R) {
                y3 = y1;
                y4 = y2;
                x3 = x4 = x1 + WIDTH;
            } else {
                goto nextDataset; // An unrecognised position: draw no scale
            }

            // The direction and length of the image's edges
            if (sg->ColKeyPos == SW_COLKEYPOS_T) {
                Lx = xmax - xmin;
                Ly = WIDTH;
                ThetaX = M_PI / 2;
                ThetaY = M_PI;
            } else if (sg->ColKeyPos == SW_COLKEYPOS_B) {
                Lx = xmax - xmin;
                Ly = WIDTH;
                ThetaX = M_PI / 2;
                ThetaY = 0;
            } else if (sg->ColKeyPos == SW_COLKEYPOS_L) {
                Lx = ymax - ymin;
                Ly = WIDTH;
                ThetaX = 0;
                ThetaY = M_PI / 2;
            } else if (sg->ColKeyPos == SW_COLKEYPOS_R) {
                Lx = ymax - ymin;
                Ly = WIDTH;
                ThetaX = 0;
                ThetaY = 3 * M_PI / 2;
            } else {
                goto nextDataset; // An unrecognised position: draw no scale
            }

            // Paint bitmap image portion of colorscale
            img.type = BMP_COLOUR_BMP;
            img.colour = BMP_COLOUR_RGB;
            img.pal_len = 0;
            img.palette = NULL;
            img.trans = transparent;
            img.alpha = ppl_memAlloc(XSize * YSize);
            img.unblended = NULL;
            img.height = YSize;
            img.width = XSize;
            img.depth = 24;
            img.data_len = 3 * XSize * YSize;
            img.data = ppl_memAlloc(3 * XSize * YSize);
            img.TargetCompression = BMP_ENCODING_FLATE;
            // Failure to allocate memory is reported as an error
            if ((img.data == NULL) || (img.alpha == NULL)) {
                ppl_error(&x->c->errcontext, ERR_MEMORY, -1, -1, "Out of memory (o).");
                goto POST_BITMAP;
            }

            // Set CMin, CMax
            const double CMin = pd->CMinFinal;
            const double CMax = pd->CMaxFinal;
            const unsigned char CLog = (sg->Clog[0] == SW_BOOL_TRUE);

            // Get pointer to variable c1 in the user's variable space
            ppl_contextGetVarPointer(x->c, v, &CVar, &CDummy);
            // Without renormalisation, c1 takes the units of the data; otherwise it is dimensionless
            if (sg->Crenorm[0] == SW_BOOL_FALSE) {
                *CVar = data->firstEntries[2];
                CVar->flagComplex = 0;
                CVar->imag = 0.0;
            } else
                pplObjNum(CVar, 0, 0,
                          0); // c1...c4 are dimensionless numbers in range 0-1, regardless of units of input data

            // Populate bitmap data array
            for (p = 0, j = YSize - 1; j >= 0; j--) // Postscript images are top-first. Data block is bottom-first.
                // Color each pixel of the scale, with c1 running across its range
                for (int i = 0; i < XSize; i++) {
                    // Set value of c1
                    if (sg->Crenorm[0] == SW_BOOL_FALSE) {
                        if (!CLog) CVar->real = CMin + (CMax - CMin) * ((double) i) / (XSize - 1);
                        else CVar->real = CMin * pow(CMax / CMin, ((double) i) / (XSize - 1));
                    } else CVar->real = ((double) i) / (XSize - 1);

                    // Color the pixel
                    const pplObj *C1Var = CVar;
                    if (colormapPixel(x, sg, C1Var, img.data + p, img.alpha + p / 3, msg, sizeof(msg))) return 1;
                    p += 3;
                }
#ifdef FLATE_DISABLE
            if (img.TargetCompression == BMP_ENCODING_FLATE) img.TargetCompression = BMP_ENCODING_NULL;
#endif
            compressPostscriptImage(x, &img);

            // Write postscript image
            fprintf(x->epsbuffer, "gsave\n");
            fprintf(x->epsbuffer, "[ %.2f %.2f %.2f %.2f %.2f %.2f ] concat\n", Lx * sin(ThetaX), Lx * cos(ThetaX),
                    Ly * sin(ThetaY), Ly * cos(ThetaY), x3, y3);
            writePostscriptImage(x, &img);
            fprintf(x->epsbuffer, "grestore\n");

        // Restore the variable c1, and draw the scale's axes and ends
        POST_BITMAP:
            // Restore variable c1 in the user's variable space
            if (CVar != NULL) {
                char v[3] = "c1";
                ppl_contextRestoreVarPointer(x->c, v, &CDummy);
            }

            // Paint inner-facing scale
            theta = ((sg->ColKeyPos == SW_COLKEYPOS_T) || (sg->ColKeyPos == SW_COLKEYPOS_B)) ? M_PI : (M_PI / 2);
            if (Lr) theta = theta + M_PI;
            eps_plot_axispaint(x, &ww, &pd->C1Axis, 0, GSL_NAN, Lr, x1, y1, NULL, x2, y2, NULL, theta, theta, &dummy,
                               0);

            // Paint lines at top/bottom of scale
            eps_core_SetLinewidth(x, EPS_AXES_LINEWIDTH * EPS_DEFAULT_LINEWIDTH, 1, 0.0);
            fprintf(x->epsbuffer, "newpath %.2f %.2f moveto %.2f %.2f lineto stroke\n", x1, y1, x3, y3);
            fprintf(x->epsbuffer, "newpath %.2f %.2f moveto %.2f %.2f lineto stroke\n", x2, y2, x4, y4);

            // Paint outer-facing scale
            eps_plot_axispaint(x, &ww, &pd->C1Axis, 0, GSL_NAN, !Lr, x3, y3, NULL, x4, y4, NULL, theta + M_PI,
                               theta + M_PI, &dummy, 1);
        }
    // Move on to the next dataset
    nextDataset:
        pd = pd->next;
        k++;
    }
    return 0;
}
