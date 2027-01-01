// eps_axis.c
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

// Draws standalone axes, which are added to the canvas with the axis command. These have copies of the settings of all
// of the user's axes, just as graphs do, but only one of them is drawn. This means that the routines which decide the
// ranges and ticks of the axes of graphs can also be used for standalone axes, and that they can be linked to the axes
// of graphs, and vice versa. These functions are called in the order below as canvasDraw.c works through the phases of
// drawing a canvas.

#define _PPL_EPS_AXIS_C 1

#include <stdlib.h>
#include <stdio.h>
#include <math.h>

#include <gsl/gsl_math.h>

#include "canvasItems.h"
#include "settings/settings.h"
#include "settings/settingTypes.h"
#include "settings/withWords_fns.h"

#include "epsMaker/eps_axis.h"
#include "epsMaker/eps_comm.h"
#include "epsMaker/eps_core.h"
#include "epsMaker/eps_plot.h"
#include "epsMaker/eps_plot_axespaint.h"
#include "epsMaker/eps_plot_linkedaxes.h"
#include "epsMaker/eps_plot_ticking.h"
#include "epsMaker/eps_settings.h"

//! getAxis - Look up one of the axes of a canvas item
//! \param [in] item - The canvas item
//! \param [in] xyz - The direction of the axis (0=x, 1=y, 2=z)
//! \param [in] n - The number of the axis
//! \return The axis

static pplset_axis *getAxis(const canvas_item *item, const int xyz, const int n) {
    if (xyz == 0) return &item->XAxes[n];
    if (xyz == 1) return &item->YAxes[n];
    return &item->ZAxes[n];
}

//! eps_axis_ReadAccessibleData - Prepare a standalone axis to be drawn, by working out its length and setting its range
//! \param [in] x - The state of the EPS/PS rendering process for the canvas currently being drawn

void eps_axis_ReadAccessibleData(EPSComm *x) {
    canvas_item *item = x->current;
    const double length = hypot(item->xpos2, item->ypos2);
    const double bearing = atan2(item->xpos2, item->ypos2);
    const double lengths[3] = {length, length, length}, bearings[3] = {bearing, bearing, bearing};
    pplset_axis *const axis = getAxis(item, item->axisXYZ, item->axisNum);

    // The axis is always drawn, even if the user has chosen not to display it on graphs. If it is linked to other axes
    // belonging to this same item, then we need to work out the ranges of those axes, but they are not drawn. The
    // remaining axes are not needed.
    for (int j = 0; j < 3; j++)
        for (int i = 0; i < MAX_AXES; i++) getAxis(item, j, i)->enabled = 0;
    pplset_axis *a = axis;
    for (int i = 0; i < MAX_AXES; i++) {
        a->enabled = 1;
        if ((!a->linked) || (a->LinkedAxisCanvasID > 0)) break;
        a = getAxis(item, a->LinkedAxisToXYZ, a->LinkedAxisToNum);
    }

    eps_plot_initAxes(x, lengths, bearings);
    if ((item->plotranges != NULL) && eps_plot_setAxisRange(x, axis, item->plotranges)) return;
    eps_plot_LinkedAxisForwardPropagate(x, axis, 0);
}

//! eps_axis_DecideAxisRanges - Decide the final range of a standalone axis, and where its ticks go, taking account of
//! any axis which it is linked to
//! \param [in] x - The state of the EPS/PS rendering process for the canvas currently being drawn

void eps_axis_DecideAxisRanges(EPSComm *x) {
    pplset_axis *const axis = getAxis(x->current, x->current->axisXYZ, x->current->axisNum);
    if (!axis->RangeFinalised) {
        eps_plot_LinkedAxisForwardPropagate(x, axis, 1);
        if (*x->status) return;
    }
    if (!axis->TickListFinalised) eps_plot_ticking(x, axis, x->current->settings.AxisUnitStyle, NULL);
}

//! eps_axis_YieldUpText - Collect the text items needed by a standalone axis, so that they can be typeset
//! \param [in] x - The state of the EPS/PS rendering process for the canvas currently being drawn

void eps_axis_YieldUpText(EPSComm *x) {
    eps_plot_YieldUpAxisText(x, getAxis(x->current, x->current->axisXYZ, x->current->axisNum));
}

//! eps_axis_RenderEPS - Render a standalone axis to postscript
//! \param [in] x - The state of the EPS/PS rendering process for the canvas currently being drawn

void eps_axis_RenderEPS(EPSComm *x) {
    const canvas_item *item = x->current;
    pplset_axis *const axis = getAxis(item, item->axisXYZ, item->axisNum);
    withWords ww, ww_default;
    double width;

    // Print label at top of postscript description of axis
    fprintf(x->epsbuffer, "%% Canvas item %d [axis]\n", item->id);
    eps_core_clear(x);

    // Calculate the positions of the two ends of the axis
    const double x1 = item->xpos * M_TO_PS, y1 = item->ypos * M_TO_PS;
    const double x2 = (item->xpos + item->xpos2) * M_TO_PS, y2 = (item->ypos + item->ypos2) * M_TO_PS;

    // Unless the user has chosen a style, use the same style as for the axes of graphs
    eps_plot_setAxesStyle(x, &ww_default);
    ppl_withWordsMerge(x->c, &ww, &item->with_data, &ww_default, NULL, NULL, NULL, 1);

    // Labels are placed below x-axes which run from left to right, and to the left of y- and z-axes which run upwards,
    // as on graphs. The user can move them to the other side with "set axis ... top" or "set axis ... right".
    const int labelsOnLeft = (item->axisXYZ != 0) ^ (axis->topbottom != 0);

    // The direction which points away from the axis, towards the labels
    const double bearing = atan2(x2 - x1, y2 - y1);
    const double outward = bearing + (labelsOnLeft ? -1 : 1) * M_PI / 2;

    // Set the color and width of the axis, and then draw it
    eps_core_SetColor(x, &ww, 1);
    if (eps_core_isVisible(x)) {
        const int lineType = ww.USElinetype ? ww.linetype : 1;
        const double lineWidth = ww.USElinewidth ? ww.linewidth : EPS_AXES_LINEWIDTH;
        eps_core_SetLinewidth(x, lineWidth * EPS_DEFAULT_LINEWIDTH, lineType, 0.0);
    }
    eps_plot_axispaint(x, &ww, axis, item->axisXYZ, GSL_NAN, labelsOnLeft, x1, y1, NULL, x2, y2, NULL, outward, GSL_NAN,
                       &width, 1);

    // Free with words
    ppl_withWordsDestroy(x->c, &ww);
    ppl_withWordsDestroy(x->c, &ww_default);

    // Final newline at end of canvas item
    fprintf(x->epsbuffer, "\n");
}
