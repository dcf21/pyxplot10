// canvasItems.c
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

// Implements the commands which add items to the multiplot canvas (arrow, line, box, circle, arc, ellipse, eps, image,
// piechart, plot, point, polygon and text), and those which manage it (list, delete, undelete, move, swap and clear).
// Each item is stored as a canvas_item in a list kept in order of item number, recording everything needed to draw it,
// including a copy of the settings in force when it was made; after each change, the canvas is redrawn by
// epsMaker/canvasDraw.c, and an item which fails to draw is removed again. ppl_canvas_item_textify() turns an item back
// into the command which would make it.

#define _CANVASITEMS_C 1

#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <glob.h>
#include <wordexp.h>

#include <gsl/gsl_math.h>

#include "canvasItems.h"
#include "userspace/stack.h"
#include "coreUtils/errorReport.h"
#include "datafile.h"

#include "coreUtils/dict.h"
#include "coreUtils/memAlloc.h"
#include "epsMaker/canvasDraw.h"
#include "epsMaker/eps_plot.h"
#include "epsMaker/eps_plot_styles.h"
#include "expressions/expCompile_fns.h"
#include "expressions/expEval.h"
#include "expressions/traceback_fns.h"
#include "mathsTools/dcfmath.h"
#include "settings/arrows_fns.h"
#include "settings/axes_fns.h"
#include "settings/labels_fns.h"
#include "settings/settings.h"
#include "settings/settingTypes.h"
#include "settings/withWords_fns.h"
#include "stringTools/asciidouble.h"
#include "parser/cmdList.h"
#include "parser/parser.h"
#include "userspace/context.h"
#include "userspace/garbageCollector.h"
#include "userspace/pplObj.h"
#include "userspace/pplObj_fns.h"
#include "userspace/pplObjPrint.h"
#include "userspace/unitsArithmetic.h"
#include "userspace/unitsDisp.h"


//! canvas_item_delete - Free an item on the multiplot canvas, including its settings, axes, arrows, labels, plot
//! items and any data stored with them
//! \param [in] c - The Pyxplot context
//! \param [in] ptr - The canvas item to free

static void canvas_item_delete(ppl_context *c, canvas_item *ptr) {
    // Variables for freeing the item
    canvas_itemlist *canvas_items = c->canvas_items;

    // Free the points of a polygon
    free(ptr->polygonPoints);
    ptr->polygonPoints = NULL;
    // Free the item's text
    free(ptr->text);
    ptr->text = NULL;
    free(ptr->timezone);
    ptr->timezone = NULL;
    ppl_withWordsDestroy(c, &(ptr->settings.dataStyle));
    ppl_withWordsDestroy(c, &(ptr->settings.funcStyle));
    pplExpr_free(ptr->settings.ColMapExpr);
    ptr->settings.ColMapExpr = NULL;
    pplExpr_free(ptr->settings.MaskExpr);
    ptr->settings.MaskExpr = NULL;
    pplExpr_free(ptr->settings.c1format);
    ptr->settings.c1format = NULL;
    // Free the x axes
    if (ptr->XAxes != NULL) {
        for (int i = 0; i < MAX_AXES; i++) pplaxis_destroy(c, &(ptr->XAxes[i]));
        free(ptr->XAxes);
        ptr->XAxes = NULL;
    }
    // Free the y axes
    if (ptr->YAxes != NULL) {
        for (int i = 0; i < MAX_AXES; i++) pplaxis_destroy(c, &(ptr->YAxes[i]));
        free(ptr->YAxes);
        ptr->YAxes = NULL;
    }
    // Free the z axes
    if (ptr->ZAxes != NULL) {
        for (int i = 0; i < MAX_AXES; i++) pplaxis_destroy(c, &(ptr->ZAxes[i]));
        free(ptr->ZAxes);
        ptr->ZAxes = NULL;
    }
    pplarrow_list_destroy(c, &(ptr->arrow_list));
    ppllabel_list_destroy(c, &(ptr->label_list));
    ppl_withWordsDestroy(c, &(ptr->with_data));

    // Delete range structures
    canvas_plotrange *pr = ptr->plotranges;
    // Free the list of ranges given in a plot command
    while (pr != NULL) {
        canvas_plotrange *pr2 = pr->next;
        free(pr);
        pr = pr2;
    }

    // Delete plot item descriptors
    canvas_plotdesc *pd = ptr->plotitems;
    // Free each dataset of a plot
    while (pd != NULL) {
        canvas_plotdesc *pd2 = pd->next;
        if (pd->functions != NULL)
            // Free the functions plotted
            for (int i = 0; i < pd->NFunctions; i++) {
                pplExpr_free(pd->functions[i]);
                pd->functions[i] = NULL;
            }
        if (pd->UsingList != NULL)
            // Free the using expressions
            for (int i = 0; i < pd->NUsing; i++) {
                pplExpr_free(pd->UsingList[i]);
                pd->UsingList[i] = NULL;
            }
        if (pd->vectors != NULL)
            for (int i = 0; i < pd->NFunctions; i++) ppl_garbageObject(&pd->vectors[i]);
        // Free the filename
        free(pd->filename);
        pd->filename = NULL;
        // Free the list of functions
        free(pd->functions);
        pd->functions = NULL;
        // Free the list of vectors
        free(pd->vectors);
        pd->vectors = NULL;
        // Free the label expression
        if (pd->label != NULL) {
            pplExpr_free(pd->label);
            pd->label = NULL;
        }
        // Free the select expression
        if (pd->SelectCriterion != NULL) {
            pplExpr_free(pd->SelectCriterion);
            pd->SelectCriterion = NULL;
        }
        // Free the title
        free(pd->title);
        pd->title = NULL;
        // Free the list of using expressions
        free(pd->UsingList);
        pd->UsingList = NULL;
        ppl_withWordsDestroy(c, &pd->ww);
        ppl_withWordsDestroy(c, &pd->ww_final);
        free(pd);
        pd = pd2;
    }

    // Reseal doubly-linked list
    if (ptr->prev != NULL) ptr->prev->next = ptr->next;
    else canvas_items->first = ptr->next;
    if (ptr->next != NULL) ptr->next->prev = ptr->prev;
    else canvas_items->last = ptr->prev;

    // Free the item itself
    free(ptr);
    ptr = NULL;
    return;
}

//! canvas_item_setCalendar - Record the calendars and timezone which are currently in use in a canvas item, so that any
//! dates which are displayed on it do not change if the user subsequently selects a different calendar
//! \param [in] c - The Pyxplot context
//! \param [in,out] ptr - The canvas item

static void canvas_item_setCalendar(const ppl_context *c, canvas_item *ptr) {
    const pplset_terminal *term = &c->set->term_current;
    ptr->CalendarIn = term->CalendarIn;
    ptr->CalendarOut = term->CalendarOut;
    free(ptr->timezone);
    ptr->timezone = (char *) malloc(strlen(term->timezone) + 1);
    if (ptr->timezone != NULL) strcpy(ptr->timezone, term->timezone);
}

//! canvas_itemlist_add - Add a new item to the multiplot canvas, or replace an existing item if the command
//! specifies an item number to edit. If multiplot mode is off, the canvas is cleared first. The user's current
//! settings are copied into the new item.
//! \param [in] c - The Pyxplot context
//! \param [in] command - The parser output stack of the command which creates the item
//! \param [in] type - The type of canvas item, one of the CANVAS_* constants
//! \param [out] output - Set to point to the new canvas item
//! \param [out] id - Set to the ID number of the new canvas item
//! \param [in] includeAxes - If true, also copy the user's current axes, arrows and labels into the new item
//! \return Zero on success, or one on failure

static int canvas_itemlist_add(ppl_context *c, const pplObj *command, const int type, canvas_item **output, int *id,
                               const unsigned char includeAxes) {
    canvas_item *next, *prev, **insertpointA, **insertpointB;
    int editNo;

    // If we're not in multiplot mode, clear the canvas now
    if (c->set->term_current.multiplot == SW_ONOFF_OFF) ppl_directive_clear(c, NULL, NULL, 0);
    canvas_itemlist *canvas_items = c->canvas_items;

    // Ensure that multiplot canvas list is initialised before trying to use it
    if (canvas_items == NULL) {
        canvas_items = (canvas_itemlist *) malloc(sizeof(canvas_itemlist));
        // Failure to allocate memory is reported as an error
        if (canvas_items == NULL) {
            ppl_error(&c->errcontext, ERR_MEMORY, -1, -1, "Out of memory.");
            return 1;
        }
        c->canvas_items = (void *) canvas_items;
        canvas_items->first = NULL;
        canvas_items->last = NULL;
    }

    // With no item number given, the item is added after the last one; otherwise it replaces the item with that number
    const int gotEditNo = (command[PARSE_arc_editno].objType == PPLOBJ_NUM);
    // Number the item after the last item on the canvas
    if (!gotEditNo) {
        insertpointA = &(canvas_items->last);
        next = NULL;
        prev = (*insertpointA == NULL) ? NULL : canvas_items->last;
        insertpointB = (*insertpointA == NULL) ? &(canvas_items->first) : &(canvas_items->last->next);
        const int prevId = (*insertpointA == NULL) ? 0 : canvas_items->last->id;
        editNo = prevId + 1;
        // There is a fixed limit on the number of items
        if (editNo >= MULTIPLOT_MAXINDEX) {
            ppl_error(&c->errcontext, ERR_GENERIC, -1, -1, "The multiplot canvas is full.");
            return 1;
        }
    } else {
        // Item numbers index arrays of MULTIPLOT_MAXINDEX entries, so must be within range
        const double editNoReal = command[PARSE_arc_editno].real;
        // The item number must be within range
        if (!(editNoReal > -0.5) || !(editNoReal < MULTIPLOT_MAXINDEX - 0.5)) {
            char msg[PPL_MSG_LENGTH];
            ppl_snprintfTrunc(msg, sizeof(msg), "Multiplot item numbers must be in the range 0 to %d.",
                              MULTIPLOT_MAXINDEX - 1);
            ppl_error(&c->errcontext, ERR_RANGE, -1, -1, msg);
            return 1;
        }
        editNo = (int) round(editNoReal);
        insertpointB = &(canvas_items->first);
        prev = NULL;
        // Find where the item goes in the list, which is kept in order of item number
        while ((*insertpointB != NULL) && ((*insertpointB)->id < editNo)) {
            prev = *insertpointB;
            insertpointB = &((*insertpointB)->next);
        }
        next = *insertpointB;
        // Link the item at the end of the list, or before the next item
        if (next == NULL) {
            insertpointA = &(canvas_items->last);
        } else if (next->id == editNo) {
            next = next->next;
            if (next == NULL) insertpointA = &(canvas_items->last);
            else insertpointA = &(next->prev);
            canvas_item_delete(c, *insertpointB);
        } else {
            insertpointA = &(next->prev);
        }
    }
    canvas_item *ptr = (canvas_item *) malloc(sizeof(canvas_item));
    // Failure to allocate memory is reported as an error
    if (ptr == NULL) {
        ppl_error(&c->errcontext, ERR_MEMORY, -1, -1, "Out of memory.");
        return 1;
    }
    *insertpointA = *insertpointB = ptr;
    ptr->next = next; // Link doubly-linked list
    ptr->prev = prev;
    ptr->polygonPoints = NULL;
    ptr->text = NULL;
    ptr->plotitems = NULL;
    ptr->plotranges = NULL;
    ptr->id = editNo;
    ptr->type = type;
    ptr->deleted = 0;
    ptr->ThreeDim = 0;
    ptr->timezone = NULL;
    ppl_withWordsZero(c, &ptr->with_data);
    canvas_item_setCalendar(c, ptr);

    // Copy the user's current settings
    ptr->settings = c->set->graph_current;
    ptr->settings.ColMapExpr = pplExpr_cpy(c->set->graph_current.ColMapExpr);
    ptr->settings.MaskExpr = pplExpr_cpy(c->set->graph_current.MaskExpr);
    ptr->settings.c1format = pplExpr_cpy(c->set->graph_current.c1format);
    ppl_withWordsCpy(c, &ptr->settings.dataStyle, &c->set->graph_current.dataStyle);
    ppl_withWordsCpy(c, &ptr->settings.funcStyle, &c->set->graph_current.funcStyle);
    // Graphs have their own copies of the axes
    if (includeAxes) {
        ptr->XAxes = (pplset_axis *) malloc(MAX_AXES * sizeof(pplset_axis));
        ptr->YAxes = (pplset_axis *) malloc(MAX_AXES * sizeof(pplset_axis));
        ptr->ZAxes = (pplset_axis *) malloc(MAX_AXES * sizeof(pplset_axis));
        // Report a failure to allocate memory, freeing any axes which were allocated
        if ((ptr->XAxes == NULL) || (ptr->YAxes == NULL) || (ptr->ZAxes == NULL)) {
            ppl_error(&c->errcontext, ERR_MEMORY, -1, -1, "Out of memory (A).");
            // Free the x axes
            free(ptr->XAxes);
            ptr->XAxes = NULL;
            // Free the y axes
            free(ptr->YAxes);
            ptr->YAxes = NULL;
            // Free the z axes
            free(ptr->ZAxes);
            ptr->ZAxes = NULL;
            free(ptr);
            ptr = NULL;
            ppl_error(&c->errcontext, ERR_MEMORY, -1, -1, "Out of memory.");
            return 1;
        } else {
            for (int i = 0; i < MAX_AXES; i++) pplaxis_copy(c, &(ptr->XAxes[i]), &(c->set->XAxes[i]));
            for (int i = 0; i < MAX_AXES; i++) pplaxis_copy(c, &(ptr->YAxes[i]), &(c->set->YAxes[i]));
            for (int i = 0; i < MAX_AXES; i++) pplaxis_copy(c, &(ptr->ZAxes[i]), &(c->set->ZAxes[i]));
        }
        pplarrow_list_copy(c, &ptr->arrow_list, &c->set->pplarrow_list);
        ppllabel_list_copy(c, &ptr->label_list, &c->set->ppllabel_list);
    } else {
        ptr->XAxes = ptr->YAxes = ptr->ZAxes = NULL;
        ptr->arrow_list = NULL;
        ptr->label_list = NULL;
    }

    *output = ptr; // Return pointer to the newly-created canvas item
    *id = ptr->id;
    return 0;
}

//! ppl_directive_clear - Implement the clear command, which removes all items from the multiplot canvas. Also
//! called whenever the canvas is to be cleared.
//! \param [in] c - The Pyxplot context
//! \param [in] pl - The compiled command line, used to report errors
//! \param [in] in - The parser output for the command, containing the values of its parameters
//! \param [in] interactive - Flag indicating whether the session is interactive, i.e. attached to a terminal
//! \return Zero

int ppl_directive_clear(ppl_context *c, const parserLine *pl, const parserOutput *in, const int interactive) {
    canvas_itemlist *canvas_items = c->canvas_items;

    // There is nothing to clear if the canvas has never been used
    if (canvas_items == NULL) return 0;
    canvas_item *ptr = canvas_items->first;
    // Free each item
    while (ptr != NULL) {
        canvas_item *next = ptr->next;
        ptr->prev = NULL;
        canvas_item_delete(c, ptr);
        ptr = next;
    }
    free(canvas_items);
    canvas_items = NULL;
    c->canvas_items = NULL;
    c->replotFocus = -1;
    return 0;
}

//! textifyRange - Write a range for an axis, as given in the plot and axis commands
//! \param [in] c - The Pyxplot context
//! \param [in] pr - The range
//! \param [in,out] output - Character buffer to which to append the range
//! \param [in] outLen - The size of the buffer <output>
//! \param [in,out] i - The length of the string in <output>

static void textifyRange(ppl_context *c, const canvas_plotrange *pr, char *output, const size_t outLen, int *i) {
    pplObj v;
    ppl_strAppendChar(output, outLen, i, '[');
    if (pr->AutoMinSet) ppl_strAppendChar(output, outLen, i, '*');
    // The minimum, or * if automatic
    if (pr->MinSet) {
        v = pr->unit;
        v.real = pr->min;
        ppl_strAppendf(output, outLen, i, "%s", ppl_unitsNumericDisplay(c, &v, 0, 0, 0));
    }
    // A colon, if either limit is given
    if (pr->MinSet || pr->MaxSet || pr->AutoMinSet || pr->AutoMaxSet) {
        ppl_strAppendf(output, outLen, i, "%s", ":");
    }
    if (pr->AutoMaxSet) ppl_strAppendChar(output, outLen, i, '*');
    // The maximum, or * if automatic
    if (pr->MaxSet) {
        v = pr->unit;
        v.real = pr->max;
        ppl_strAppendf(output, outLen, i, "%s", ppl_unitsNumericDisplay(c, &v, 0, 0, 0));
    }
    ppl_strAppendf(output, outLen, i, "%s", "]");
}

//! ppl_canvas_item_textify - Write the command which would need to be typed to produce a given canvas item
//! \param [in] c - The Pyxplot context
//! \param [in] ptr - The canvas item
//! \param [out] output - Character buffer into which to write the command
//! \param [in] outLen - The size of the buffer <output>
//! \return Pointer to <output>

char *ppl_canvas_item_textify(ppl_context *c, canvas_item *ptr, char *output, const size_t outLen) {
    // Write the command for the item's type, with all of its parameters
    int i;
    if (ptr->type == CANVAS_ARROW) // Produce textual representations of arrow commands
    {
        ppl_snprintfTrunc(
                output, outLen, "%s item %d from %s,%s to %s,%s with %s",
                (ptr->ArrowType == SW_ARROWTYPE_NOHEAD) ? "line" : "arrow", ptr->id,
                ppl_numericDisplayDefault(c, ptr->xpos * 100, 0),
                ppl_numericDisplayDefault(c, ptr->ypos * 100, 1),
                ppl_numericDisplayDefault(c, (ptr->xpos + ptr->xpos2) * 100, 2),
                ppl_numericDisplayDefault(c, (ptr->ypos + ptr->ypos2) * 100, 3),
                *(char **) ppl_fetchSettingName(&c->errcontext, ptr->ArrowType, SW_ARROWTYPE_INT,
                                                (void *) SW_ARROWTYPE_STR, sizeof(char *)));
        i = strlen(output);
        {
            char words[LSTR_LENGTH];
            ppl_withWordsPrint(c, &ptr->with_data, words, sizeof(words));
            if (words[0] != '\0') ppl_strAppendf(output, outLen, &i, " %s", words);
        }
    } else if (ptr->type == CANVAS_BOX) // Produce textual representations of box commands
    {
        ppl_snprintfTrunc(output, outLen, "box item %d ", ptr->id);
        i = strlen(output);
        ppl_strAppendf(output, outLen, &i, ptr->xpos2set ? "at %s,%s width %s height %s" : "from %s,%s to %s,%s",
                       ppl_numericDisplayDefault(c, ptr->xpos * 100, 0),
                       ppl_numericDisplayDefault(c, ptr->ypos * 100, 1),
                       ppl_numericDisplayDefault(c, (ptr->xpos * (!ptr->xpos2set) + ptr->xpos2) * 100, 2),
                       ppl_numericDisplayDefault(c, (ptr->ypos * (!ptr->xpos2set) + ptr->ypos2) * 100, 3));
        ppl_strAppendf(output, outLen, &i, " rotate %s", ppl_numericDisplayDefault(c, ptr->rotation * 180 / M_PI, 2));
        ppl_withWordsAppend(c, &ptr->with_data, output, outLen, &i);
    } else if (ptr->type == CANVAS_CIRC) // Produce textual representations of circle commands
    {
        ppl_snprintfTrunc(
                output, outLen, "%s item %d at %s,%s radius %s", ptr->xfset ? "arc" : "circle", ptr->id,
                ppl_numericDisplayDefault(c, ptr->xpos * 100, 0),
                ppl_numericDisplayDefault(c, ptr->ypos * 100, 1),
                ppl_numericDisplayDefault(c, ptr->xpos2 * 100, 2));
        i = strlen(output);
        // The position of the focus, if given
        if (ptr->xfset) {
            ppl_strAppendf(
                    output, outLen, &i, " from %s to %s",
                    ppl_numericDisplayDefault(c, ptr->xf * 180 / M_PI, 0),
                    ppl_numericDisplayDefault(c, ptr->yf * 180 / M_PI, 1));
            i += strlen(output + i);
        }
        ppl_withWordsAppend(c, &ptr->with_data, output, outLen, &i);
    } else if (ptr->type == CANVAS_ELLPS) // Produce textual representations of ellipse commands
    {
        ppl_snprintfTrunc(output, outLen, "ellipse item %d", ptr->id);
        i = strlen(output);
        if (ptr->x1set)
            ppl_strAppendf(output, outLen, &i, " from %s,%s to %s,%s",
                           ppl_numericDisplayDefault(c, ptr->x1 * 100, 0),
                           ppl_numericDisplayDefault(c, ptr->y1 * 100, 1),
                           ppl_numericDisplayDefault(c, ptr->x2 * 100, 2),
                           ppl_numericDisplayDefault(c, ptr->y2 * 100, 3));
        i += strlen(output + i);
        if (ptr->xcset)
            ppl_strAppendf(output, outLen, &i, " centre %s,%s",
                           ppl_numericDisplayDefault(c, ptr->xc * 100, 0),
                           ppl_numericDisplayDefault(c, ptr->yc * 100, 1));
        i += strlen(output + i);
        if (ptr->xfset)
            ppl_strAppendf(output, outLen, &i, " focus %s,%s",
                           ppl_numericDisplayDefault(c, ptr->xf * 100, 0),
                           ppl_numericDisplayDefault(c, ptr->yf * 100, 1));
        i += strlen(output + i);
        if (ptr->aset)
            ppl_strAppendf(output, outLen, &i, " SemiMajorAxis %s",
                           ppl_numericDisplayDefault(c, ptr->a * 100, 0));
        i += strlen(output + i);
        if (ptr->bset)
            ppl_strAppendf(output, outLen, &i, " SemiMinorAxis %s",
                           ppl_numericDisplayDefault(c, ptr->b * 100, 0));
        i += strlen(output + i);
        if (ptr->eccset)
            ppl_strAppendf(output, outLen, &i, " eccentricity %s",
                           ppl_numericDisplayDefault(c, ptr->ecc, 0));
        i += strlen(output + i);
        if (ptr->slrset)
            ppl_strAppendf(output, outLen, &i, " SemiLatusRectum %s",
                           ppl_numericDisplayDefault(c, ptr->slr * 100, 0));
        i += strlen(output + i);
        if (ptr->arcset)
            ppl_strAppendf(output, outLen, &i, " arc from %s to %s",
                           ppl_numericDisplayDefault(c, ptr->arcfrom * 180 / M_PI, 0),
                           ppl_numericDisplayDefault(c, ptr->arcto * 180 / M_PI, 1));
        ppl_strAppendf(output, outLen, &i, " rotate %s", ppl_numericDisplayDefault(c, ptr->rotation * 180 / M_PI, 0));
        ppl_withWordsAppend(c, &ptr->with_data, output, outLen, &i);
    } else if (ptr->type == CANVAS_EPS) // Produce textual representations of eps commands
    {
        ppl_snprintfTrunc(output, outLen, "eps item %d ", ptr->id);
        i = strlen(output);
        ppl_strEscapify(ptr->text, output + i, outLen - i);
        i += strlen(output + i);
        ppl_strAppendf(output, outLen, &i, " at %s,%s",
                       ppl_numericDisplayDefault(c, ptr->xpos * 100, 0),
                       ppl_numericDisplayDefault(c, ptr->ypos * 100, 1));
        if (ptr->xpos2set)
            ppl_strAppendf(output, outLen, &i, " width %s",
                           ppl_numericDisplayDefault(c, ptr->xpos2 * 100, 0));
        i += strlen(output + i);
        if (ptr->ypos2set)
            ppl_strAppendf(output, outLen, &i, " height %s",
                           ppl_numericDisplayDefault(c, ptr->ypos2 * 100, 0));
        i += strlen(output + i);
        ppl_strAppendf(output, outLen, &i, " rotate %s", ppl_numericDisplayDefault(c, ptr->rotation * 180 / M_PI, 2));
        // The clip option
        if (ptr->clip) {
            ppl_strAppendf(output, outLen, &i, " clip");
        }
        // The calcbbox option
        if (ptr->calcbbox) {
            ppl_strAppendf(output, outLen, &i, " calcbbox");
        }
    } else if (ptr->type == CANVAS_IMAGE) // Produce textual representations of image commands
    {
        ppl_snprintfTrunc(output, outLen, "image item %d ", ptr->id);
        i = strlen(output);
        ppl_strEscapify(ptr->text, output + i, outLen - i);
        i += strlen(output + i);
        ppl_strAppendf(output, outLen, &i, " at %s,%s",
                       ppl_numericDisplayDefault(c, ptr->xpos * 100, 0),
                       ppl_numericDisplayDefault(c, ptr->ypos * 100, 1));
        // The smooth option
        if (ptr->smooth) {
            ppl_strAppendf(output, outLen, &i, " smooth");
        }
        // The notransparent option
        if (ptr->NoTransparency) {
            ppl_strAppendf(output, outLen, &i, " NoTransparency");
        }
        // A custom transparent color
        if (ptr->CustomTransparency) {
            ppl_strAppendf(output, outLen, &i, " transparent rgb%d:%d:%d", ptr->TransColR, ptr->TransColG,
                           ptr->TransColB);
        }
        if (ptr->xpos2set)
            ppl_strAppendf(output, outLen, &i, " width %s",
                           ppl_numericDisplayDefault(c, ptr->xpos2 * 100, 0));
        i += strlen(output + i);
        if (ptr->ypos2set)
            ppl_strAppendf(output, outLen, &i, " height %s",
                           ppl_numericDisplayDefault(c, ptr->ypos2 * 100, 0));
        i += strlen(output + i);
        ppl_strAppendf(output, outLen, &i, " rotate %s", ppl_numericDisplayDefault(c, ptr->rotation * 180 / M_PI, 2));
    } else if (ptr->type == CANVAS_PIE) // Produce textual representations of piechart commands
    {

        // A piechart command, followed by the description of its data
        ppl_snprintfTrunc(output, outLen, "piechart item %d", ptr->id);
        i = strlen(output);
        const canvas_plotdesc *pd = ptr->plotitems;
        // Describe the dataset, if there is one
        if (pd != NULL) {
            // Data from a file or vectors, or from functions
            if (!pd->function) {
                // The data file or vectors
                if ((pd->filename != NULL) || (pd->vectors != NULL)) {
                    ppl_strAppendChar(output, outLen, &i, ' ');
                    ppl_strEscapify(pd->filename, output + i, outLen - i);
                    i += strlen(output + i); // Filename of datafile we are plotting
                }
            } else
                for (int j = 0; j < pd->NFunctions; j++) // Print out the list of functions which we are plotting
                {
                    ppl_strAppendChar(output, outLen, &i, (j != 0) ? ':' : ' ');
                    ppl_strAppendStripped(output, outLen, &i, pd->functions[j]->ascii);
                }
            // The every modifier, with up to six fields
            for (int e = 0; e < pd->EverySet; e++)
                ppl_strAppendf(output, outLen, &i, e ? ":%ld" : " every %ld", pd->EveryList[e]);
            // The format of the labels
            if (ptr->text == NULL) {
                ppl_strAppendf(output, outLen, &i, " format auto");
            } else {
                ppl_strAppendf(output, outLen, &i, " format %s", ptr->text);
            }
            // The index modifier
            if (pd->IndexSet) {
                ppl_strAppendf(output, outLen, &i, " index %d", pd->index);
            } // Print index to use
            // The label modifier, and the position of the labels
            if ((pd->label != NULL) || (ptr->ArrowType != SW_PIEKEYPOS_AUTO)) {
                ppl_strAppendf(output, outLen, &i, " label %s",
                               *(char **) ppl_fetchSettingName(&c->errcontext, ptr->ArrowType, SW_PIEKEYPOS_INT,
                                                               (void *) SW_PIEKEYPOS_STR, sizeof(char *)));
                if (pd->label != NULL)
                    ppl_strAppendf(output, outLen, &i, " %s", pd->label->ascii); // Print label string
                i += strlen(output + i);
            }
            // The select modifier
            if (pd->SelectCriterion != NULL) {
                ppl_strAppendf(output, outLen, &i, " select %s", pd->SelectCriterion->ascii);
            } // Print select criterion
            ppl_withWordsAppend(c, &pd->ww, output, outLen, &i);
            i += strlen(output + i);
            ppl_strAppendf(output, outLen, &i, " using %s", (pd->UsingRowCols == DATAFILE_COL) ? "columns" : "rows");
            i += strlen(output + i); // Print using list
            // Each using item
            for (int j = 0; j < pd->NUsing; j++) {
                ppl_strAppendChar(output, outLen, &i, (j != 0) ? ':' : ' ');
                ppl_strAppendf(output, outLen, &i, "%s", pd->UsingList[j]->ascii);
            }
        }
    } else if (ptr->type == CANVAS_AXIS) // Produce textual representations of axis commands
    {
        ppl_snprintfTrunc(output, outLen, "axis item %d %c%d", ptr->id, "xyz"[ptr->axisXYZ], ptr->axisNum);
        i = strlen(output);
        if (ptr->plotranges != NULL) {
            ppl_strAppendChar(output, outLen, &i, ' ');
            textifyRange(c, ptr->plotranges, output, outLen, &i);
        }
        ppl_strAppendf(output, outLen, &i, " from %s,%s",
                       ppl_numericDisplayDefault(c, ptr->xpos * 100, 0),
                       ppl_numericDisplayDefault(c, ptr->ypos * 100, 1));
        ppl_strAppendf(output, outLen, &i, " to %s,%s",
                       ppl_numericDisplayDefault(c, (ptr->xpos + ptr->xpos2) * 100, 0),
                       ppl_numericDisplayDefault(c, (ptr->ypos + ptr->ypos2) * 100, 1));
        ppl_withWordsAppend(c, &ptr->with_data, output, outLen, &i);
    } else if (ptr->type == CANVAS_PLOT) // Produce textual representations of plot commands
    {
        unsigned char pr_first = 1, pd_first = 1;

        // A plot command, followed by its ranges and the description of each dataset
        ppl_snprintfTrunc(output, outLen, "plot item %d", ptr->id);
        i = strlen(output);
        if (ptr->ThreeDim) ppl_strAppendf(output, outLen, &i, "%s", " 3d");
        i += strlen(output + i);
        const canvas_plotrange *pr = ptr->plotranges; // Print out plot ranges
        // Write each range
        while (pr != NULL) {
            // Separate the ranges with spaces
            if (pr_first) {
                ppl_strAppendChar(output, outLen, &i, ' ');
                pr_first = 0;
            }
            textifyRange(c, pr, output, outLen, &i);
            pr = pr->next;
        }
        canvas_plotdesc *pd = ptr->plotitems; // Print out plotted items one by one
        // Write each dataset, separated by commas
        while (pd != NULL) {
            // Separate the datasets with commas
            if (pd_first) {
                pd_first = 0;
            } else {
                ppl_strAppendChar(output, outLen, &i, ',');
            }
            // Parametric plots
            if (pd->parametric) {
                ppl_strAppendf(output, outLen, &i, " parametric");
            }
            // The range of t
            if (pd->TRangeSet) {
                ppl_strAppendf(output, outLen, &i, " [%s:%s]", ppl_unitsNumericDisplay(c, &pd->Tmin, 0, 0, 0),
                               ppl_unitsNumericDisplay(c, &pd->Tmax, 1, 0, 0));
            }
            // The range of v
            if (pd->VRangeSet) {
                ppl_strAppendf(output, outLen, &i, " [%s:%s]", ppl_unitsNumericDisplay(c, &pd->Vmin, 0, 0, 0),
                               ppl_unitsNumericDisplay(c, &pd->Vmax, 1, 0, 0));
            }
            // Data from a file or vectors, or from functions
            if ((!pd->function) || (pd->vectors != NULL)) {
                // The data file, or the vectors
                if (pd->filename != NULL) {
                    ppl_strAppendChar(output, outLen, &i, ' ');
                    ppl_strEscapify(pd->filename, output + i, outLen - i);
                    i += strlen(output + i); // Filename of datafile we are plotting
                }
            } else
                for (int j = 0; j < pd->NFunctions; j++) // Print out the list of functions which we are plotting
                {
                    ppl_strAppendChar(output, outLen, &i, (j != 0) ? ':' : ' ');
                    ppl_strAppendStripped(output, outLen, &i, pd->functions[j]->ascii);
                }
            if (pd->axis1set || pd->axis2set || pd->axis3set) // Print axes to use
            {
                ppl_strAppendf(output, outLen, &i, "%s", " axes ");
                // The first axis
                if (pd->axis1set) {
                    ppl_strAppendf(output, outLen, &i, "%c%d", "xyzc"[pd->axis1xyz], pd->axis1);
                }
                // The second axis
                if (pd->axis2set) {
                    ppl_strAppendf(output, outLen, &i, "%c%d", "xyzc"[pd->axis2xyz], pd->axis2);
                }
                // The third axis
                if (pd->axis3set) {
                    ppl_strAppendf(output, outLen, &i, "%c%d", "xyzc"[pd->axis3xyz], pd->axis3);
                }
            }
            // The every modifier, with up to six fields
            for (int e = 0; e < pd->EverySet; e++)
                ppl_strAppendf(output, outLen, &i, e ? ":%ld" : " every %ld", pd->EveryList[e]);
            // The index modifier
            if (pd->IndexSet) {
                ppl_strAppendf(output, outLen, &i, " index %d", pd->index);
            } // Print index to use
            // The label modifier
            if (pd->label != NULL) {
                ppl_strAppendf(output, outLen, &i, " label %s", pd->label->ascii);
            } // Print label string
            // The select modifier
            if (pd->SelectCriterion != NULL) {
                ppl_strAppendf(output, outLen, &i, " select %s", pd->SelectCriterion->ascii);
            } // Print select criterion
            if (pd->ContinuitySet) // Print continuous / discontinuous flag
            {
                // The continuity of the data
                if (pd->continuity == DATAFILE_DISCONTINUOUS) {
                    ppl_strAppendf(output, outLen, &i, " discontinuous");
                } else {
                    ppl_strAppendf(output, outLen, &i, " continuous");
                }
            }
            // The title, or notitle
            if (pd->NoTitleSet) {
                ppl_strAppendf(output, outLen, &i, "%s", " notitle");
            } // notitle is set
            // A title given by the user
            else if (pd->TitleSet) {
                ppl_strAppendf(output, outLen, &i, "%s", " title ");
                ppl_strEscapify(pd->title, output + i, outLen - i);
                i += strlen(output + i);
            }
            ppl_withWordsAppend(c, &pd->ww, output, outLen, &i);
            ppl_strAppendf(output, outLen, &i, " using %s", (pd->UsingRowCols == DATAFILE_COL) ? "columns" : "rows");
            i += strlen(output + i); // Print using list
            // Each using item
            for (int j = 0; j < pd->NUsing; j++) {
                ppl_strAppendChar(output, outLen, &i, (j != 0) ? ':' : ' ');
                ppl_strAppendf(output, outLen, &i, "%s", pd->UsingList[j]->ascii);
            }
            pd = pd->next;
        }
    } else if (ptr->type == CANVAS_POINT) // Produce textual representations of point commands
    {
        ppl_snprintfTrunc(
                output, outLen, "point item %d at %s,%s", ptr->id,
                ppl_numericDisplayDefault(c, ptr->xpos * 100, 0),
                ppl_numericDisplayDefault(c, ptr->ypos * 100, 1));
        i = strlen(output);
        // A point's label
        if (ptr->text != NULL) {
            ppl_strAppendf(output, outLen, &i, " label ");
            ppl_strEscapify(ptr->text, output + i, outLen - i);
            i += strlen(output + i);
        }
        ppl_withWordsAppend(c, &ptr->with_data, output, outLen, &i);
    } else if (ptr->type == CANVAS_POLYGON) // Produce textual representations of polygon commands
    {
        ppl_snprintfTrunc(output, outLen, "polygon item %d [", ptr->id);
        i = strlen(output);
        // Each point of a polygon
        for (int p = 0; p < ptr->NpolygonPoints; p++) {
            if (p > 0) ppl_strAppendChar(output, outLen, &i, ',');
            ppl_strAppendf(output, outLen, &i, "[%s,%s]",
                           ppl_numericDisplayDefault(c, ptr->polygonPoints[2 * p] * 100, 0),
                           ppl_numericDisplayDefault(c, ptr->polygonPoints[2 * p + 1] * 100, 1));
        }
        ppl_strAppendf(output, outLen, &i, "]");
        ppl_withWordsAppend(c, &ptr->with_data, output, outLen, &i);
    } else if (ptr->type == CANVAS_TEXT) // Produce textual representations of text commands
    {
        ppl_snprintfTrunc(output, outLen, "text item %d ", ptr->id);
        i = strlen(output);
        ppl_strEscapify(ptr->text, output + i, outLen - i);
        i += strlen(output + i);
        ppl_strAppendf(output, outLen, &i, " at %s,%s rotate %s gap %s",
                       ppl_numericDisplayDefault(c, ptr->xpos * 100, 0),
                       ppl_numericDisplayDefault(c, ptr->ypos * 100, 1),
                       ppl_numericDisplayDefault(c, ptr->rotation * 180 / M_PI, 2),
                       ppl_numericDisplayDefault(c, ptr->xpos2 * 100, 3));
        ppl_withWordsAppend(c, &ptr->with_data, output, outLen, &i);
    } else {
        ppl_snprintfTrunc(output, outLen, "[unknown object]");
    } // Ooops.
    return output;
}

//! ppl_directive_list - Implement the list command, which lists the items on the multiplot canvas
//! \param [in] c - The Pyxplot context
//! \param [in] pl - The compiled command line, used to report errors
//! \param [in] in - The parser output for the command, containing the values of its parameters
//! \param [in] interactive - Flag indicating whether the session is interactive, i.e. attached to a terminal
//! \return Zero

int ppl_directive_list(ppl_context *c, const parserLine *pl, const parserOutput *in, const int interactive) {
    char msg[LSTR_LENGTH];
    const canvas_itemlist *canvas_items = c->canvas_items;

    // There is nothing to list if the canvas has never been used
    ppl_report(&c->errcontext, "# ID   Command");
    if (canvas_items == NULL) return 0;
    canvas_item *ptr = canvas_items->first;
    // List each item, marking those which have been deleted
    while (ptr != NULL) {
        ppl_snprintfTrunc(msg, sizeof(msg), "%5d  %s", ptr->id, (ptr->deleted) ? "[deleted] " : "");
        const int i = strlen(msg);
        ppl_canvas_item_textify(c, ptr, msg + i, sizeof(msg) - i);
        ppl_report(&c->errcontext, msg);
        ptr = ptr->next;
    }
    return 0;
}

//! canvas_delete - Mark an item on the multiplot canvas as deleted, so that it is no longer drawn. It can be restored
//! with the undelete command.
//! \param [in] c - The Pyxplot context
//! \param [in] id - The ID number of the item to delete
//! \return Zero on success, or one if there is no item with that ID number

static int canvas_delete(ppl_context *c, const int id) {
    char msg[PPL_MSG_LENGTH];
    const canvas_itemlist *canvas_items = c->canvas_items;
    canvas_item *ptr = canvas_items->first;
    while ((ptr != NULL) && (ptr->id != id)) ptr = ptr->next;
    // Report an item which does not exist
    if (ptr == NULL) {
        ppl_snprintfTrunc(msg, sizeof(msg), "There is no multiplot item with ID %d.", id);
        ppl_warning(&c->errcontext, ERR_GENERIC, msg);
        return 1;
    } else {
        ptr->deleted = 1;
    }
    return 0;
}

//! canvas_redisplay - Redraw the multiplot canvas after it has been changed, if the display is enabled. If an item
//! which has just been added cannot be drawn, it is removed from the canvas again.
//! \param [in] c - The Pyxplot context
//! \param [in] iterDepth - The depth of recursion, used to prevent infinite recursion
//! \param [in] id - The id number of the item which has just been added, or -1 if no item has been added
//! \param [in] itemName - The name of the type of item which has just been added, used in error messages
//! \return Zero on success, or one on failure

static int canvas_redisplay(ppl_context *c, const int iterDepth, const int id, const char *itemName) {
    if ((c->set->term_current.display != SW_ONOFF_ON) || cancellationFlag) return 0;
    unsigned char *unsuccessful_ops = (unsigned char *) malloc(MULTIPLOT_MAXINDEX);
    // Failure to allocate memory is reported as an error
    if (unsuccessful_ops == NULL) {
        ppl_error(&c->errcontext, ERR_MEMORY, -1, -1, "Out of memory.");
        return 1;
    }
    ppl_canvas_draw(c, unsuccessful_ops, iterDepth);
    const int failed = (id >= 0) && unsuccessful_ops[id];
    free(unsuccessful_ops);
    if (!failed) return 0;

    // If the new item could not be drawn, remove it again
    char msg[128];
    canvas_delete(c, id);
    snprintf(msg, sizeof(msg), "%s has been removed from multiplot, because it generated an error.", itemName);
    ppl_error(&c->errcontext, ERR_GENERIC, -1, -1, msg);
    return 1;
}

//! ppl_directive_delete - Implement the delete command, which removes items from the multiplot canvas
//! \param [in] c - The Pyxplot context
//! \param [in] pl - The compiled command line, used to report errors
//! \param [in] in - The parser output for the command, containing the values of its parameters
//! \param [in] interactive - Flag indicating whether the session is interactive, i.e. attached to a terminal
//! \param [in] iterDepth - The depth of recursion, used to prevent infinite recursion
//! \return Zero on success, or one on failure

int ppl_directive_delete(ppl_context *c, const parserLine *pl, const parserOutput *in, const int interactive,
                         const int iterDepth) {
    const pplObj *stk = in->stk;
    const canvas_itemlist *canvas_items = c->canvas_items;

    // Report a canvas which has never been used
    if (canvas_items == NULL) {
        ppl_snprintfTrunc(c->errStat.errBuff, sizeof(c->errStat.errBuff), "%s",
                          "There are currently no items on the multiplot canvas.");
        ppl_tbAddLine(c, pl, ERR_GENERIC, 0, "");
        return 1;
    }

    // Delete each item named
    int pos = PARSE_delete_deleteno;
    // Walk the linked list of item numbers on the parser stack
    while ((stk[pos].objType == PPLOBJ_NUM) && (stk[pos].real > 0)) {
        pos = (int) round(stk[pos].real);
        const int id = (int) round(stk[pos + PARSE_delete_number_deleteno].real);
        canvas_delete(c, id);
    }

    // Redisplay the canvas as required
    return canvas_redisplay(c, iterDepth, -1, NULL);
}

//! ppl_directive_undelete - Implement the undelete command, which restores items which have been deleted from the
//! multiplot canvas
//! \param [in] c - The Pyxplot context
//! \param [in] pl - The compiled command line, used to report errors
//! \param [in] in - The parser output for the command, containing the values of its parameters
//! \param [in] interactive - Flag indicating whether the session is interactive, i.e. attached to a terminal
//! \param [in] iterDepth - The depth of recursion, used to prevent infinite recursion
//! \return Zero on success, or one on failure

int ppl_directive_undelete(ppl_context *c, const parserLine *pl, const parserOutput *in, const int interactive,
                           const int iterDepth) {
    char msg[PPL_MSG_LENGTH];
    const pplObj *stk = in->stk;
    const canvas_itemlist *canvas_items = c->canvas_items;

    // Report a canvas which has never been used
    if (canvas_items == NULL) {
        ppl_snprintfTrunc(c->errStat.errBuff, sizeof(c->errStat.errBuff), "%s",
                          "There are currently no items on the multiplot canvas.");
        ppl_tbAddLine(c, pl, ERR_GENERIC, 0, "");
        return 1;
    }

    // Restore each item named
    int pos = PARSE_undelete_undeleteno;
    // Walk the linked list of item numbers on the parser stack
    while ((stk[pos].objType == PPLOBJ_NUM) && (stk[pos].real > 0)) {
        pos = (int) round(stk[pos].real);
        const int id = (int) round(stk[pos + PARSE_undelete_number_undeleteno].real);
        canvas_item *ptr = canvas_items->first;
        while ((ptr != NULL) && (ptr->id != id)) ptr = ptr->next;
        // Report an item which does not exist
        if (ptr == NULL) {
            ppl_snprintfTrunc(msg, sizeof(msg), "There is no multiplot item with ID %d.", id);
            ppl_warning(&c->errcontext, ERR_GENERIC, msg);
            return 1;
        } else {
            ptr->deleted = 0;
        }
    }

    // Redisplay the canvas as required
    return canvas_redisplay(c, iterDepth, -1, NULL);
}

//! ppl_directive_move - Implement the move command, which moves an item on the multiplot canvas to a new position,
//! optionally rotating it
//! \param [in] c - The Pyxplot context
//! \param [in] pl - The compiled command line, used to report errors
//! \param [in] in - The parser output for the command, containing the values of its parameters
//! \param [in] interactive - Flag indicating whether the session is interactive, i.e. attached to a terminal
//! \param [in] iterDepth - The depth of recursion, used to prevent infinite recursion
//! \return Zero on success, or one on failure

int ppl_directive_move(ppl_context *c, const parserLine *pl, const parserOutput *in, const int interactive,
                       const int iterDepth) {
    char msg[PPL_MSG_LENGTH];
    const pplObj *stk = in->stk;
    const canvas_itemlist *canvas_items = c->canvas_items;

    // Report a canvas which has never been used
    if (canvas_items == NULL) {
        ppl_snprintfTrunc(c->errStat.errBuff, sizeof(c->errStat.errBuff), "%s",
                          "There are currently no items on the multiplot canvas.");
        ppl_tbAddLine(c, pl, ERR_GENERIC, 0, "");
        return 1;
    }

    // Read the item number and its new position and rotation
    const int moveno = (int) round(stk[PARSE_move_moveno].real);
    const double x = stk[PARSE_move_p].real;
    const double y = stk[PARSE_move_p + 1].real;
    const double rotation = stk[PARSE_move_rotation].real;
    const int gotRotation = (stk[PARSE_move_rotation].objType == PPLOBJ_NUM);

    // Find the item
    canvas_item *ptr = canvas_items->first;
    while ((ptr != NULL) && (ptr->id != moveno)) ptr = ptr->next;
    // Report an item which does not exist
    if (ptr == NULL) {
        ppl_snprintfTrunc(c->errStat.errBuff, sizeof(c->errStat.errBuff), "There is no multiplot item with ID %d.",
                          moveno);
        ppl_tbAddLine(c, pl, ERR_GENERIC, 0, "");
        return 1;
    }
    unsigned char rotatable = ((ptr->type != CANVAS_ARROW) && (ptr->type != CANVAS_CIRC) && (ptr->type != CANVAS_PIE) &&
                 (ptr->type != CANVAS_PLOT) && (ptr->type != CANVAS_POINT) && (ptr->type != CANVAS_AXIS));
    // Warn that items such as plots cannot be rotated
    if (gotRotation && !rotatable) {
        ppl_snprintfTrunc(msg, sizeof(msg), "It is not possible to rotate multiplot item %d.", moveno);
        ppl_warning(&c->errcontext, ERR_GENERIC, msg);
    }

    // Polygons are moved by moving each of their points; other items by their positions
    if (ptr->type == CANVAS_POLYGON) {
        // Move the polygon so that its first point is at the new position, or rotate it about its first point
        if (!gotRotation) {
            const double ox = x - ptr->polygonPoints[0];
            const double oy = y - ptr->polygonPoints[1];
            // Shift each point
            for (int c = 0; c < ptr->NpolygonPoints; c++) {
                ptr->polygonPoints[2 * c] += ox;
                ptr->polygonPoints[2 * c + 1] += oy;
            }
        } else {
            // Rotate each point about the first point, and place it relative to the new position. The first point's
            // original position is kept, since the first iteration moves it.
            const double x0 = ptr->polygonPoints[0];
            const double y0 = ptr->polygonPoints[1];
            for (int c = 0; c < ptr->NpolygonPoints; c++) {
                // The offset of this point from the first point, before it is moved
                const double ox = ptr->polygonPoints[2 * c] - x0;
                const double oy = ptr->polygonPoints[2 * c + 1] - y0;
                ptr->polygonPoints[2 * c] = ox * cos(rotation) - oy * sin(rotation) + x;
                ptr->polygonPoints[2 * c + 1] = ox * sin(rotation) + oy * cos(rotation) + y;
            }
        }
    } else if ((ptr->type != CANVAS_PLOT) &&
               (ptr->type != CANVAS_PIE)) // Most canvas items are moved using the xpos and ypos fields
    {
        ptr->xpos = x;
        ptr->ypos = y;
        if (gotRotation && rotatable) ptr->rotation = rotation;
    } else // Plots are moved using the origin fields in settings_graph
    {
        ptr->settings.OriginX.real = x;
        ptr->settings.OriginY.real = y;
    }

    // Redisplay the canvas as required
    return canvas_redisplay(c, iterDepth, -1, NULL);
}

//! ppl_directive_swap - Implement the swap command, which swaps the positions of two items in the multiplot canvas's
//! drawing order
//! \param [in] c - The Pyxplot context
//! \param [in] pl - The compiled command line, used to report errors
//! \param [in] in - The parser output for the command, containing the values of its parameters
//! \param [in] interactive - Flag indicating whether the session is interactive, i.e. attached to a terminal
//! \param [in] iterDepth - The depth of recursion, used to prevent infinite recursion
//! \return Zero on success, or one on failure

int ppl_directive_swap(ppl_context *c, const parserLine *pl, const parserOutput *in, const int interactive,
                       const int iterDepth) {
    const pplObj *stk = in->stk;
    canvas_itemlist *canvas_items = c->canvas_items;

    // Report a canvas which has never been used
    if (canvas_items == NULL) {
        ppl_snprintfTrunc(c->errStat.errBuff, sizeof(c->errStat.errBuff), "%s",
                          "There are currently no items on the multiplot canvas.");
        ppl_tbAddLine(c, pl, ERR_GENERIC, 0, "");
        return 1;
    }

    // Read the ID numbers of the items to be swapped
    const int item1 = (int) round(stk[PARSE_swap_item1].real);
    const int item2 = (int) round(stk[PARSE_swap_item2].real);

    // Seek the first item to be swapped
    canvas_item **ptr1 = &canvas_items->first;
    while ((*ptr1 != NULL) && ((*ptr1)->id != item1)) ptr1 = &((*ptr1)->next);
    // Report an item which does not exist
    if (*ptr1 == NULL) {
        ppl_snprintfTrunc(c->errStat.errBuff, sizeof(c->errStat.errBuff), "There is no multiplot item with ID %d.",
                          item1);
        ppl_tbAddLine(c, pl, ERR_GENERIC, 0, "");
        return 1;
    }

    // Seek the second item to be swapped
    canvas_item **ptr2 = &canvas_items->first;
    while ((*ptr2 != NULL) && ((*ptr2)->id != item2)) ptr2 = &((*ptr2)->next);
    // Report an item which does not exist
    if (*ptr2 == NULL) {
        ppl_snprintfTrunc(c->errStat.errBuff, sizeof(c->errStat.errBuff), "There is no multiplot item with ID %d.",
                          item2);
        ppl_tbAddLine(c, pl, ERR_GENERIC, 0, "");
        return 1;
    }

    // Do swap
    (*ptr1)->id = item2;
    (*ptr2)->id = item1;
    canvas_item *temp = *ptr1;
    *ptr1 = *ptr2;
    *ptr2 = temp;
    temp = (*ptr1)->next;
    (*ptr1)->next = (*ptr2)->next;
    (*ptr2)->next = temp;

    // Redisplay the canvas as required
    return canvas_redisplay(c, iterDepth, -1, NULL);
}

//! ppl_directive_arrow - Implement the arrow and line commands, which add an arrow or line to the multiplot canvas
//! \param [in] c - The Pyxplot context
//! \param [in] pl - The compiled command line, used to report errors
//! \param [in] in - The parser output for the command, containing the values of its parameters
//! \param [in] interactive - Flag indicating whether the session is interactive, i.e. attached to a terminal
//! \param [in] iterDepth - The depth of recursion, used to prevent infinite recursion
//! \return Zero on success, or one on failure

int ppl_directive_arrow(ppl_context *c, parserLine *pl, parserOutput *in, const int interactive, const int iterDepth) {
    // Variables for creating the item
    pplObj *stk = in->stk;
    canvas_item *ptr;
    int id;

    // Look up the start and end point of the arrow, and ensure that they are either dimensionless or in units of length
    const double x1 = stk[PARSE_arrow_p1].real;
    const double y1 = stk[PARSE_arrow_p1 + 1].real;
    const double x2 = stk[PARSE_arrow_p2].real;
    const double y2 = stk[PARSE_arrow_p2 + 1].real;

    // Add this arrow to the linked list which decribes the canvas
    if (canvas_itemlist_add(c, stk, CANVAS_ARROW, &ptr, &id, 0)) { return 1; }
    ptr->xpos = x1;
    ptr->ypos = y1;
    ptr->xpos2 = x2 - x1;
    ptr->ypos2 = y2 - y1;

    // Read in color and linewidth information, if available
    ppl_withWordsFromDict(c, in, pl, PARSE_TABLE_arrow_, 0, &ptr->with_data);

    // Work out whether this arrow is in the 'head', 'nohead' or 'twoway' style
    char *tempstr = (char *) stk[PARSE_arrow_arrow_style].auxil;
    const int gotTempstr = (stk[PARSE_arrow_arrow_style].objType == PPLOBJ_STR);
    char *tempstr2 = (char *) stk[PARSE_arrow_directive].auxil;
    if (gotTempstr)
        ptr->ArrowType = ppl_fetchSettingByName(&c->errcontext, tempstr, SW_ARROWTYPE_INT, SW_ARROWTYPE_STR);
    else ptr->ArrowType = (strcmp(tempstr2, "arrow") == 0) ? SW_ARROWTYPE_HEAD : SW_ARROWTYPE_NOHEAD;

    // Redisplay the canvas as required
    return canvas_redisplay(c, iterDepth, id, "Arrow");
}

//! readRange - Read the range of an axis which is given in the plot or axis command, e.g. [0:10]
//! \param [in] c - The Pyxplot context
//! \param [in] pl - The compiled command line, used to report errors
//! \param [in] charpos - The position of the range on the command line, used to report errors
//! \param [in,out] rangePtr - The range, which is allocated if it is NULL. Otherwise, any limits which are not given in
//! the command are left unchanged.
//! \param [in] nr - The number of the range, counting from zero
//! \param [in] min - The lower limit, if it is a numerical object
//! \param [in] max - The upper limit, if it is a numerical object
//! \param [in] minAuto - True if the lower limit is to be set automatically
//! \param [in] maxAuto - True if the upper limit is to be set automatically
//! \return Zero on success, or one on failure

static int readRange(ppl_context *c, parserLine *pl, const int charpos, canvas_plotrange **rangePtr, const int nr,
                     const pplObj *min, const pplObj *max, const int minAuto, const int maxAuto) {
    const int gotMin = (min->objType == PPLOBJ_NUM) || (min->objType == PPLOBJ_DATE) || (min->objType == PPLOBJ_BOOL);
    const int gotMax = (max->objType == PPLOBJ_NUM) || (max->objType == PPLOBJ_DATE) || (max->objType == PPLOBJ_BOOL);

    // Make a new range, if the plot does not already have one in this position
    if (*rangePtr == NULL) {
        *rangePtr = (canvas_plotrange *) malloc(sizeof(canvas_plotrange));
        if (*rangePtr == NULL) {
            ppl_error(&c->errcontext, ERR_MEMORY, -1, -1, "Out of memory (1).");
            return 1;
        }
        pplObjNum(&(*rangePtr)->unit, 0, 0, 0);
        (*rangePtr)->min = (*rangePtr)->max = 0.0;
        (*rangePtr)->MinSet = (*rangePtr)->MaxSet = (*rangePtr)->AutoMinSet = (*rangePtr)->AutoMaxSet = 0;
        (*rangePtr)->next = NULL;
    }

    // The limits must have the same type
    if (gotMin && gotMax && (min->objType != max->objType)) {
        ppl_snprintfTrunc(
                c->errStat.errBuff, sizeof(c->errStat.errBuff),
                "Minimum and maximum limits specified in range %d have conflicting types of <%s> and <%s>.",
                nr + 1, pplObjTypeNames[min->objType], pplObjTypeNames[max->objType]);
        ppl_tbAddLine(c, pl, ERR_TYPE, charpos, "");
        return 1;
    }
    // The limits must have the same units
    if (gotMin && gotMax && !ppl_unitsDimEqual(min, max)) {
        ppl_snprintfTrunc(
                c->errStat.errBuff, sizeof(c->errStat.errBuff),
                "Minimum and maximum limits specified in range %d have conflicting units of <%s> and <%s>.",
                nr + 1, ppl_printUnit(c, min, NULL, NULL, 0, 0, 0),
                ppl_printUnit(c, max, NULL, NULL, 1, 0, 0));
        ppl_tbAddLine(c, pl, ERR_UNIT, charpos, "");
        return 1;
    }

    // A minimum alone must have the same type as any existing maximum
    if (gotMin && (!gotMax) && (!maxAuto) && ((*rangePtr)->MaxSet) &&
        (min->objType != (*rangePtr)->unit.objType)) {
        ppl_snprintfTrunc(
                c->errStat.errBuff, sizeof(c->errStat.errBuff),
                "Minimum and maximum limits specified in range %d have conflicting types of <%s> and <%s>.",
                nr + 1, pplObjTypeNames[min->objType], pplObjTypeNames[(*rangePtr)->unit.objType]);
        ppl_tbAddLine(c, pl, ERR_TYPE, charpos, "");
        return 1;
    }
    if (gotMin && (!gotMax) && (!maxAuto) && ((*rangePtr)->MaxSet) &&
        (!ppl_unitsDimEqual(min, &(*rangePtr)->unit))) {
        ppl_snprintfTrunc(
                c->errStat.errBuff, sizeof(c->errStat.errBuff),
                "Minimum and maximum limits specified in range %d have conflicting units of <%s> and <%s>.",
                nr + 1, ppl_printUnit(c, min, NULL, NULL, 0, 0, 0),
                ppl_printUnit(c, &(*rangePtr)->unit, NULL, NULL, 1, 0, 0));
        ppl_tbAddLine(c, pl, ERR_UNIT, charpos, "");
        return 1;
    }

    // A maximum alone must have the same type as any existing minimum
    if (gotMax && (!gotMin) && (!minAuto) && ((*rangePtr)->MinSet) &&
        (max->objType != (*rangePtr)->unit.objType)) {
        ppl_snprintfTrunc(
                c->errStat.errBuff, sizeof(c->errStat.errBuff),
                "Minimum and maximum limits specified in range %d have conflicting types of <%s> and <%s>.",
                nr + 1, pplObjTypeNames[(*rangePtr)->unit.objType], pplObjTypeNames[max->objType]);
        ppl_tbAddLine(c, pl, ERR_TYPE, charpos, "");
        return 1;
    }
    if (gotMax && (!gotMin) && (!minAuto) && ((*rangePtr)->MinSet) &&
        (!ppl_unitsDimEqual(max, &(*rangePtr)->unit))) {
        ppl_snprintfTrunc(
                c->errStat.errBuff, sizeof(c->errStat.errBuff),
                "Minimum and maximum limits specified in range %d have conflicting units of <%s> and <%s>.",
                nr + 1, ppl_printUnit(c, &(*rangePtr)->unit, NULL, NULL, 0, 0, 0),
                ppl_printUnit(c, max, NULL, NULL, 1, 0, 0));
        ppl_tbAddLine(c, pl, ERR_UNIT, charpos, "");
        return 1;
    }

    // An automatic minimum
    if (minAuto) {
        (*rangePtr)->AutoMinSet = 1;
        (*rangePtr)->MinSet = 0;
        (*rangePtr)->min = 0.0;
    }
    // An automatic maximum
    if (maxAuto) {
        (*rangePtr)->AutoMaxSet = 1;
        (*rangePtr)->MaxSet = 0;
        (*rangePtr)->max = 0.0;
    }
    // A minimum given
    if (gotMin) {
        (*rangePtr)->AutoMinSet = 0;
        (*rangePtr)->MinSet = 1;
        (*rangePtr)->min = min->real;
        (*rangePtr)->unit = *min;
        (*rangePtr)->unit.real = 1.0;
    }
    // A maximum given
    if (gotMax) {
        (*rangePtr)->AutoMaxSet = 0;
        (*rangePtr)->MaxSet = 1;
        (*rangePtr)->max = max->real;
        (*rangePtr)->unit = *max;
        (*rangePtr)->unit.real = 1.0;
    }
    return 0;
}

//! ppl_directive_axis - Implement the axis command, which adds a standalone axis to the multiplot canvas
//! \param [in] c - The Pyxplot context
//! \param [in] pl - The compiled command line, used to report errors
//! \param [in] in - The parser output for the command, containing the values of its parameters
//! \param [in] interactive - Flag indicating whether the session is interactive, i.e. attached to a terminal
//! \param [in] iterDepth - The depth of recursion, used to prevent infinite recursion
//! \return Zero on success, or one on failure

int ppl_directive_axis(ppl_context *c, parserLine *pl, parserOutput *in, const int interactive, const int iterDepth) {
    pplObj *stk = in->stk;
    canvas_item *ptr;
    int id;

    // Add this axis to the linked list which describes the canvas, with a copy of the current settings of all axes
    if (canvas_itemlist_add(c, stk, CANVAS_AXIS, &ptr, &id, 1)) { return 1; }

    // Look up the start and end points of the axis
    ptr->xpos = stk[PARSE_axis_p1].real;
    ptr->ypos = stk[PARSE_axis_p1 + 1].real;
    ptr->xpos2 = stk[PARSE_axis_p2].real - ptr->xpos;
    ptr->ypos2 = stk[PARSE_axis_p2 + 1].real - ptr->ypos;

    // Work out which axis's settings to use. The default is x1.
    ptr->axisXYZ = 0;
    ptr->axisNum = 1;
    if (stk[PARSE_axis_axis].objType == PPLOBJ_NUM) {
        ptr->axisXYZ = (int) round(stk[PARSE_axis_axis].exponent[0]);
        ptr->axisNum = (int) round(stk[PARSE_axis_axis].real);
    }

    // Read the range of the axis, if one is given
    const int gotMin = (stk[PARSE_axis_min].objType == PPLOBJ_NUM);
    const int gotMax = (stk[PARSE_axis_max].objType == PPLOBJ_NUM);
    const int minAuto = (stk[PARSE_axis_minauto].objType == PPLOBJ_STR);
    const int maxAuto = (stk[PARSE_axis_maxauto].objType == PPLOBJ_STR);
    if ((gotMin || gotMax || minAuto || maxAuto) &&
        readRange(c, pl, in->stkCharPos[gotMin ? PARSE_axis_min : PARSE_axis_max], &ptr->plotranges, 0,
                  &stk[PARSE_axis_min], &stk[PARSE_axis_max], minAuto, maxAuto)) {
        canvas_delete(c, id);
        return 1;
    }

    // Read in color and linewidth information, if available
    ppl_withWordsFromDict(c, in, pl, PARSE_TABLE_axis_, 0, &ptr->with_data);

    // Redisplay the canvas as required
    return canvas_redisplay(c, iterDepth, id, "Axis");
}

//! ppl_directive_box - Implement the box command, which adds a rectangle to the multiplot canvas
//! \param [in] c - The Pyxplot context
//! \param [in] pl - The compiled command line, used to report errors
//! \param [in] in - The parser output for the command, containing the values of its parameters
//! \param [in] interactive - Flag indicating whether the session is interactive, i.e. attached to a terminal
//! \param [in] iterDepth - The depth of recursion, used to prevent infinite recursion
//! \return Zero on success, or one on failure

int ppl_directive_box(ppl_context *c, parserLine *pl, parserOutput *in, const int interactive, const int iterDepth) {
    // Variables for creating the item
    pplObj *stk = in->stk;
    canvas_item *ptr;
    int id;

    // Look up the positions of the two corners of the box
    const double x1 = stk[PARSE_box_p1].real;
    const double y1 = stk[PARSE_box_p1 + 1].real;
    const double x2 = stk[PARSE_box_p2].real;
    const int gotx2 = (stk[PARSE_box_p2].objType == PPLOBJ_NUM);
    const double y2 = stk[PARSE_box_p2 + 1].real;
    const double x3 = stk[PARSE_box_p3].real;
    const double y3 = stk[PARSE_box_p3 + 1].real;
    const double ang = stk[PARSE_box_rotation].real;
    const int gotAng = (stk[PARSE_box_rotation].objType == PPLOBJ_NUM);
    const double width = stk[PARSE_box_width].real;
    const int gotWidth = (stk[PARSE_box_width].objType == PPLOBJ_NUM);
    const double height = stk[PARSE_box_height].real;
    const int gotHeight = (stk[PARSE_box_height].objType == PPLOBJ_NUM);

    if ((!gotx2) && ((!gotWidth) || (!gotHeight))) // If box is specified in width/height format, both must be specified
    {
        ppl_snprintfTrunc(
                c->errStat.errBuff, sizeof(c->errStat.errBuff),
                "When a box is specified with given width and height, both width and height must be specified.");
        ppl_tbAddLine(c, pl, ERR_SYNTAX, 0, "");
        return 1;
    }

    // Add this box to the linked list which decribes the canvas
    if (canvas_itemlist_add(c, stk, CANVAS_BOX, &ptr, &id, 0)) { return 1; }
    ptr->xpos = gotx2 ? x1 : x3;
    ptr->ypos = gotx2 ? y1 : y3;
    if (gotx2) // Box is specified by two corners
    {
        ptr->xpos2 = x2 - ptr->xpos;
        ptr->ypos2 = y2 - ptr->ypos;
        ptr->xpos2set = 0; // Rotation should be about CENTRE of box
    } else // Box is specified with width and height
    {
        ptr->xpos2 = width;
        ptr->ypos2 = height;
        ptr->xpos2set = 1; // Rotation should be about fixed corner of box
    }
    if (gotAng) {
        ptr->rotation = ang;
    } // Rotation angle is zero if not specified
    else {
        ptr->rotation = 0.0;
    }

    // Read in color and linewidth information, if available
    ppl_withWordsFromDict(c, in, pl, PARSE_TABLE_box_, 0, &ptr->with_data);

    // Redisplay the canvas as required
    return canvas_redisplay(c, iterDepth, id, "Box");
}

//! ppl_directive_circle - Implement the circle and arc commands, which add a circle or circular arc to the multiplot
//! canvas
//! \param [in] c - The Pyxplot context
//! \param [in] pl - The compiled command line, used to report errors
//! \param [in] in - The parser output for the command, containing the values of its parameters
//! \param [in] interactive - Flag indicating whether the session is interactive, i.e. attached to a terminal
//! \param [in] iterDepth - The depth of recursion, used to prevent infinite recursion
//! \return Zero on success, or one on failure

int ppl_directive_circle(ppl_context *c, parserLine *pl, parserOutput *in, const int interactive, const int iterDepth) {
    // Variables for creating the item
    pplObj *stk = in->stk;
    canvas_item *ptr;
    int id;

    // Look up the position of the centre of the circle and its radius
    const char *tempstr = (char *) stk[PARSE_circle_directive].auxil;
    const int amArc = (strcmp(tempstr, "arc") == 0);
    const double x = stk[PARSE_circle_p].real;
    const double y = stk[PARSE_circle_p + 1].real;
    const double r = stk[PARSE_circle_r].real;
    const double a1 = stk[PARSE_arc_angle1].real;
    const int gota1 = amArc && (stk[PARSE_arc_angle1].objType == PPLOBJ_NUM);
    const double a2 = stk[PARSE_arc_angle2].real;

    // Add this circle to the linked list which decribes the canvas
    if (canvas_itemlist_add(c, stk, CANVAS_CIRC, &ptr, &id, 0)) { return 1; }
    ptr->xpos = x;
    ptr->ypos = y;
    ptr->xpos2 = r;
    // An arc's start and end angles, if given
    if (gota1) {
        ptr->xfset = 1;
        ptr->xf = a1;
        ptr->yf = a2;
    } // arc command
    else {
        ptr->xfset = 0;
    } // circle command

    // Read in color and linewidth information, if available
    ppl_withWordsFromDict(c, in, pl, amArc ? PARSE_TABLE_arc_ : PARSE_TABLE_circle_, 0, &ptr->with_data);

    // Redisplay the canvas as required
    return canvas_redisplay(c, iterDepth, id, "Circle");
}

//! ppl_directive_ellipse - Implement the ellipse command, which adds an ellipse to the multiplot canvas. The ellipse
//! may be specified by several different combinations of its centre, foci, axis lengths and eccentricity.
//! \param [in] c - The Pyxplot context
//! \param [in] pl - The compiled command line, used to report errors
//! \param [in] in - The parser output for the command, containing the values of its parameters
//! \param [in] interactive - Flag indicating whether the session is interactive, i.e. attached to a terminal
//! \param [in] iterDepth - The depth of recursion, used to prevent infinite recursion
//! \return Zero on success, or one on failure

int ppl_directive_ellipse(ppl_context *c, const parserLine *pl, parserOutput *in, const int interactive,
                          const int iterDepth) {
    pplObj *stk = in->stk;
    canvas_item *ptr;
    int e = 0, r = 0, p = 0, id;

    // Look up the input parameters which define the ellipse
    double ang = stk[PARSE_ellipse_rotation].real;
    const int gotAng = (stk[PARSE_ellipse_rotation].objType == PPLOBJ_NUM);
    const double x1 = stk[PARSE_ellipse_p1].real;
    const int gotX1 = (stk[PARSE_ellipse_p1].objType == PPLOBJ_NUM);
    const double y1 = stk[PARSE_ellipse_p1 + 1].real;
    const double x2 = stk[PARSE_ellipse_p2].real;
    const double y2 = stk[PARSE_ellipse_p2 + 1].real;
    double xc = stk[PARSE_ellipse_center].real;
    const int gotXc = (stk[PARSE_ellipse_center].objType == PPLOBJ_NUM);
    double yc = stk[PARSE_ellipse_center + 1].real;
    const double xf = stk[PARSE_ellipse_focus].real;
    const int gotXf = (stk[PARSE_ellipse_focus].objType == PPLOBJ_NUM);
    const double yf = stk[PARSE_ellipse_focus + 1].real;
    const double a2 = stk[PARSE_ellipse_majoraxis].real;
    const int gotA2 = (stk[PARSE_ellipse_majoraxis].objType == PPLOBJ_NUM);
    const double b2 = stk[PARSE_ellipse_minoraxis].real;
    const int gotB2 = (stk[PARSE_ellipse_minoraxis].objType == PPLOBJ_NUM);
    double a = stk[PARSE_ellipse_semimajoraxis].real;
    int gotA = (stk[PARSE_ellipse_semimajoraxis].objType == PPLOBJ_NUM);
    double b = stk[PARSE_ellipse_semiminoraxis].real;
    int gotB = (stk[PARSE_ellipse_semiminoraxis].objType == PPLOBJ_NUM);
    double slr = stk[PARSE_ellipse_slr].real;
    int gotSlr = (stk[PARSE_ellipse_slr].objType == PPLOBJ_NUM);
    const double lr = stk[PARSE_ellipse_lr].real;
    const int gotLr = (stk[PARSE_ellipse_lr].objType == PPLOBJ_NUM);
    double ecc = stk[PARSE_ellipse_eccentricity].real;
    int gotEcc = (stk[PARSE_ellipse_eccentricity].objType == PPLOBJ_NUM);

    // Read the angles of an arc, if given
    const double arcfrom = stk[PARSE_ellipse_arcfrom].real;
    const int gotarc = (stk[PARSE_ellipse_arcfrom].objType == PPLOBJ_NUM);
    const double arcto = stk[PARSE_ellipse_arcto].real;

    // Count number of input parameters that have been supplied, to make sure we have a suitable set
    if (gotAng) {
        r++;
    } else {
        ang = 0.0;
    }
    if (gotXc) { p++; }
    if (gotXf) { p++; }
    if (gotA2) { e++; }
    if (gotB2) { e++; }
    if (gotA) { e++; }
    if (gotB) { e++; }
    // The eccentricity
    if (gotEcc) {
        e++;
        // The eccentricity must be between zero and one
        if ((ecc < 0.0) || (ecc >= 1.0)) {
            strcpy(c->errStat.errBuff, "Supplied eccentricity is not in the range 0 <= e < 1.");
            ppl_tbAddLine(c, pl, ERR_NUMERICAL, 0, "");
            return 1;
        }
    }
    if (gotSlr) { e++; }
    if (gotLr) { e++; }

    // Major axis length is a drop-in replacement for the semi-major axis length
    if (gotA2) {
        a = a2 / 2;
        gotA = 1;
    }
    // A minor axis length is a drop-in replacement for the semi-minor axis length
    if (gotB2) {
        b = b2 / 2;
        gotB = 1;
    }
    // A latus rectum is a drop-in replacement for the semi-latus rectum
    if (gotLr) {
        slr = lr / 2;
        gotSlr = 1;
    }

    // Check that we have been supplied an appropriate set of inputs
    if ((!gotX1) && (((p == 2) && ((e != 1) || (r != 0))) || ((p < 2) && (e != 2)))) {
        strcpy(c->errStat.errBuff,
               "Ellipse command has received an inappropriate set of inputs. Must specify either the position of both the centre and focus of the ellipse, and one further piece of information out of the major axis length, the minor axis length, the eccentricity or the semi-latus rectum, or the position of one of these two points, the rotation angle of the major axis of the ellipse, and two further pieces of information.");
        ppl_tbAddLine(c, pl, ERR_GENERIC, 0, "");
        return 1;
    }

    // Convert inputs such that we have the position of the centre of the ellipse and major/minor axes
    if (gotX1) // User has specified two corners of the ellipse
    {
        xc = (x2 + x1) / 2.0;
        yc = (y2 + y1) / 2.0;
        a = fabs(x2 - x1) / 2.0;
        b = fabs(y2 - y1) / 2.0;
    } else if (p == 2) // User has specified both centre and focus of the ellipse, and one further piece of information
    {
        // Measure the angle of the major axis from the centre to the focus
        ang = (ppl_dblEqual(xc, xf) && ppl_dblEqual(yc, yf)) ? 0.0 : atan2(yc - yf, xc - xf);
        xc = xc;
        yc = yc;

        if (gotA) // Additional piece of information was major axis...
        {
            a = fabs(a);
            ecc = hypot(xc - xf, yc - yf) / a;
            // The eccentricity must be between zero and one
            if ((ecc < 0.0) || (ecc >= 1.0)) {
                strcpy(c->errStat.errBuff,
                       "Supplied semi-major axis length is shorter than the distance between the supplied focus and centre of the ellipse. No ellipse may have such parameters.");
                ppl_tbAddLine(c, pl, ERR_NUMERICAL, 0, "");
                return 1;
            }
            // A circle has its focus at its centre
            b = (ppl_dblEqual(ecc, 0.0)) ? a : a * sqrt(1.0 - pow(ecc, 2));
        } else if (gotB) // minor axis...
        {
            b = fabs(b);
            a = hypot(hypot(xc - xf, yc - yf), b);
            // The semi-minor axis may not exceed the semi-major axis
            if (b > a) {
                strcpy(c->errStat.errBuff,
                       "Supplied minor axis length is longer than the implied major axis length of the ellipse.");
                ppl_tbAddLine(c, pl, ERR_NUMERICAL, 0, "");
                return 1;
            }
            ecc = sqrt(1.0 - pow(b / a, 2.0));
        } else if (gotEcc) // eccentricity...
        {
            a = hypot(xc - xf, yc - yf) / ecc;
            // A circle has its focus at its centre
            b = (ppl_dblEqual(ecc, 0.0)) ? a : a * sqrt(1.0 - pow(ecc, 2));
        } else if (gotSlr) // or semi-latus rectum...
        {
            const double ratio = hypot(xc - xf, yc - yf) / slr;
            ecc = (sqrt(1 + 4 * pow(ratio, 2)) - 1.0) / (2 * ratio);
            // The eccentricity must be between zero and one
            if ((ecc < 0.0) || (ecc >= 1.0)) {
                strcpy(c->errStat.errBuff, "Eccentricity implied for ellipse is not in the range 0 <= e < 1.");
                ppl_tbAddLine(c, pl, ERR_NUMERICAL, 0, "");
                return 1;
            }
            a = hypot(xc - xf, yc - yf) / ecc;
            b = a * sqrt(1.0 - pow(ecc, 2.0));
        } else {
            strcpy(c->errStat.errBuff, "Flow control error in ellipse command.");
            ppl_tbAddLine(c, pl, ERR_INTERNAL, 0, "");
            return 1;
        }
    } else // User has specified centre / focus of ellipse and two further pieces of information...
    {
        if (gotA && gotB) // major and minor axes...
        {
            a = fabs(a);
            b = fabs(b);
            // The semi-minor axis may not exceed the semi-major axis
            if (b > a) {
                strcpy(c->errStat.errBuff,
                       "Supplied minor axis length is longer than the supplied major axis length of the ellipse.");
                ppl_tbAddLine(c, pl, ERR_NUMERICAL, 0, "");
                ppl_tbAddLine(c, pl, ERR_NUMERICAL, 0, "");
                return 1;
            }
            ecc = sqrt(1.0 - pow(b / a, 2.0));
        } else if (gotA && gotEcc) // major axis and eccentricity...
        {
            a = fabs(a);
            b = a * sqrt(1.0 - pow(ecc, 2.0));
        } else if (gotA && gotSlr) // major axis and SLR...
        {
            a = fabs(a);
            // The semi-latus rectum may not exceed the semi-major axis
            if (fabs(slr) > a) {
                strcpy(c->errStat.errBuff,
                       "Supplied semi-latus rectum is longer than the supplied semi-major axis length of the ellipse. No ellipse may have such parameters.");
                ppl_tbAddLine(c, pl, ERR_NUMERICAL, 0, "");
                return 1;
            }
            ecc = sqrt(1.0 - fabs(slr) / a);
            b = a * sqrt(1.0 - pow(ecc, 2.0));
        } else if (gotB && gotEcc) // minor axis and eccentricity...
        {
            b = fabs(b);
            a = b / sqrt(1.0 - pow(ecc, 2.0));
        } else if (gotB && gotSlr) // minor axis and SLR...
        {
            b = fabs(b);
            // The semi-latus rectum may not exceed the semi-minor axis
            if (fabs(slr) > b) {
                strcpy(c->errStat.errBuff,
                       "Supplied semi-latus rectum is longer than the supplied semi-minor axis length of the ellipse. No ellipse may have such parameters.");
                ppl_tbAddLine(c, pl, ERR_NUMERICAL, 0, "");
                return 1;
            }
            ecc = sqrt(1.0 - pow(fabs(slr) / b, 2.0));
            a = b / sqrt(1.0 - pow(ecc, 2.0));
        } else if (gotEcc && gotSlr) // eccentricity and SLR...
        {
            a = fabs(slr) / (1.0 - pow(ecc, 2.0));
            b = a * sqrt(1.0 - pow(ecc, 2.0));
        } else {
            strcpy(c->errStat.errBuff, "Flow control error in ellipse command.");
            ppl_tbAddLine(c, pl, ERR_INTERNAL, 0, "");
            return 1;
        }

        if (gotXc) // User has specified the centre of the ellipse
        {
            xc = xc;
            yc = yc;
        } else if (!gotXf) // User has specified neither the centre nor a focus of the ellipse; use origin as centre
        {
            xc = c->set->graph_current.OriginX.real;
            yc = c->set->graph_current.OriginY.real;
        } else // User has specified the focus of the ellipse... convert to the centre by translating distance a * eccentricity
        {
            xc = xf + a * ecc * cos(ang);
            yc = yf + a * ecc * sin(ang);
        }
    }

    // Add this ellipse to the linked list which decribes the canvas
    if (canvas_itemlist_add(c, stk, CANVAS_ELLPS, &ptr, &id, 0)) { return 1; }
    ptr->xpos = xc;
    ptr->ypos = yc;
    ptr->xpos2 = a;
    ptr->ypos2 = b;
    ptr->rotation = ang;

    // Add the exact parameterisation which we have been given to canvas item, so that "list" command prints it out in the form originally supplied
    ptr->x1set = ptr->xcset = ptr->xfset = ptr->aset = ptr->bset = ptr->eccset = ptr->slrset = 0;
    ptr->x1 = ptr->y1 = ptr->x2 = ptr->y2 = ptr->xc = ptr->yc = ptr->xf = ptr->yf = ptr->ecc = ptr->slr = 0.0;
    ptr->arcset = 0;
    // Record which parameters were given, so that the item can be listed as it was typed
    if (gotX1) {
        ptr->x1set = 1;
        ptr->x1 = x1;
        ptr->y1 = y1;
        ptr->x2 = x2;
        ptr->y2 = y2;
    } else if (gotXc || !gotXf) {
        ptr->xcset = 1;
        ptr->xc = xc;
        ptr->yc = yc;
    }
    // The focus
    if (gotXf) {
        ptr->xfset = 1;
        ptr->xf = xf;
        ptr->yf = yf;
    }
    // The semi-major axis
    if (gotA) {
        ptr->aset = 1;
        ptr->a = a;
    }
    // The semi-minor axis
    if (gotB) {
        ptr->bset = 1;
        ptr->b = b;
    }
    // The eccentricity
    if (gotEcc) {
        ptr->eccset = 1;
        ptr->ecc = ecc;
    }
    // The semi-latus rectum
    if (gotSlr) {
        ptr->slrset = 1;
        ptr->slr = slr;
    }
    // The angles of the arc
    if (gotarc) {
        ptr->arcset = 1;
        ptr->arcfrom = arcfrom;
        ptr->arcto = arcto;
    }

    // Read in color and linewidth information, if available
    ppl_withWordsFromDict(c, in, pl, PARSE_TABLE_ellipse_, 0, &ptr->with_data);

    // Redisplay the canvas as required
    return canvas_redisplay(c, iterDepth, id, "Ellipse");
}

//! canvas_addImage - Add an EPS or bitmap image to the multiplot canvas, setting its filename, position, rotation
//! and size from the parser output of the eps or image command
//! \param [in] c - The Pyxplot context
//! \param [in] stk - The parser output for the command
//! \param [in] type - The type of canvas item, CANVAS_EPS or CANVAS_IMAGE
//! \param [in] pFilename - The position in <stk> of the filename
//! \param [in] pPos - The position in <stk> of the x and y coordinates of the image
//! \param [in] pRot - The position in <stk> of the rotation of the image
//! \param [in] pWidth - The position in <stk> of the width of the image
//! \param [in] pHeight - The position in <stk> of the height of the image
//! \param [out] ptr - The new canvas item
//! \param [out] id - The id number of the new canvas item
//! \return Zero on success, or one on failure

static int canvas_addImage(ppl_context *c, pplObj *stk, const int type, const int pFilename, const int pPos,
                           const int pRot, const int pWidth, const int pHeight, canvas_item **ptr, int *id) {
    const char *fname = (char *) stk[pFilename].auxil;
    char *text = (char *) malloc(strlen(fname) + 1);
    // Failure to allocate memory is reported as an error
    if (text == NULL) {
        ppl_error(&c->errcontext, ERR_MEMORY, -1, -1, "Out of memory.");
        return 1;
    }
    strcpy(text, fname);

    // Add this image to the linked list which describes the canvas
    if (canvas_itemlist_add(c, stk, type, ptr, id, 0)) {
        free(text);
        return 1;
    }

    // Store each property which was given, using defaults for the others
    canvas_item *p = *ptr;
    p->text = text;
    p->xpos = (stk[pPos].objType == PPLOBJ_NUM) ? stk[pPos].real : c->set->graph_current.OriginX.real;
    p->ypos = (stk[pPos + 1].objType == PPLOBJ_NUM) ? stk[pPos + 1].real : c->set->graph_current.OriginY.real;
    p->rotation = (stk[pRot].objType == PPLOBJ_NUM) ? stk[pRot].real : 0.0;
    p->xpos2set = (stk[pWidth].objType == PPLOBJ_NUM);
    p->xpos2 = p->xpos2set ? stk[pWidth].real : 0.0;
    p->ypos2set = (stk[pHeight].objType == PPLOBJ_NUM);
    p->ypos2 = p->ypos2set ? stk[pHeight].real : 0.0;
    return 0;
}

//! ppl_directive_eps - Implement the eps command, which adds an encapsulated PostScript image to the multiplot canvas
//! \param [in] c - The Pyxplot context
//! \param [in] pl - The compiled command line, used to report errors
//! \param [in] in - The parser output for the command, containing the values of its parameters
//! \param [in] interactive - Flag indicating whether the session is interactive, i.e. attached to a terminal
//! \param [in] iterDepth - The depth of recursion, used to prevent infinite recursion
//! \return Zero on success, or one on failure

int ppl_directive_eps(ppl_context *c, const parserLine *pl, const parserOutput *in, const int interactive,
                      const int iterDepth) {
    pplObj *stk = in->stk;
    canvas_item *ptr;
    int id;
    if (canvas_addImage(c, stk, CANVAS_EPS, PARSE_eps_filename, PARSE_eps_p, PARSE_eps_rotation, PARSE_eps_width,
                        PARSE_eps_height, &ptr, &id))
        return 1;
    ptr->clip = (stk[PARSE_eps_clip].objType != PPLOBJ_ZOM);
    ptr->calcbbox = (stk[PARSE_eps_calcbbox].objType != PPLOBJ_ZOM);

    // Redisplay the canvas as required
    return canvas_redisplay(c, iterDepth, id, "EPS image");
}

//! ppl_directive_point - Implement the point command, which adds a point, optionally labelled, to the multiplot
//! canvas
//! \param [in] c - The Pyxplot context
//! \param [in] pl - The compiled command line, used to report errors
//! \param [in] in - The parser output for the command, containing the values of its parameters
//! \param [in] interactive - Flag indicating whether the session is interactive, i.e. attached to a terminal
//! \param [in] iterDepth - The depth of recursion, used to prevent infinite recursion
//! \return Zero on success, or one on failure

int ppl_directive_point(ppl_context *c, parserLine *pl, parserOutput *in, const int interactive, const int iterDepth) {
    // Variables for creating the item
    pplObj *stk = in->stk;
    canvas_item *ptr;
    int id;

    // Look up the position of the point, and ensure that it is either dimensionless or in units of length
    const double x = stk[PARSE_point_p].real;
    const double y = stk[PARSE_point_p + 1].real;

    // Add this point to the linked list which decribes the canvas
    if (canvas_itemlist_add(c, stk, CANVAS_POINT, &ptr, &id, 0)) { return 1; }
    ptr->xpos = x;
    ptr->ypos = y;

    // Read in color and linewidth information, if available
    ppl_withWordsFromDict(c, in, pl, PARSE_TABLE_point_, 0, &ptr->with_data);

    // See whether this point is labelled
    if (stk[PARSE_point_label].objType == PPLOBJ_STR) {
        char *tempstr = (char *) stk[PARSE_point_label].auxil;
        char *text = (char *) malloc(strlen(tempstr) + 1);
        // Failure to allocate memory is reported as an error
        if (text == NULL) {
            ppl_error(&c->errcontext, ERR_MEMORY, -1, -1, "Out of memory (I).");
            return 1;
        }
        strcpy(text, tempstr);
        ptr->text = text;
    } else {
        ptr->text = NULL;
    }

    // Redisplay the canvas as required
    return canvas_redisplay(c, iterDepth, id, "Point");
}

//! ppl_directive_polygon - Implement the polygon command, which adds a polygon to the multiplot canvas
//! \param [in] c - The Pyxplot context
//! \param [in] pl - The compiled command line, used to report errors
//! \param [in] in - The parser output for the command, containing the values of its parameters
//! \param [in] interactive - Flag indicating whether the session is interactive, i.e. attached to a terminal
//! \param [in] iterDepth - The depth of recursion, used to prevent infinite recursion
//! \return Zero on success, or one on failure

int ppl_directive_polygon(ppl_context *c, parserLine *pl, parserOutput *in, const int interactive,
                          const int iterDepth) {
    char msg[PPL_MSG_LENGTH];
    pplObj *stk = in->stk;
    canvas_item *ptr;
    int id;

    // Count how many points have been supplied
    if (stk[PARSE_polygon_pointlist].objType != PPLOBJ_LIST) {
        ppl_snprintfTrunc(msg, sizeof(msg),
                          "List of points in polygon should have been a list; supplied object was of type <%s>.",
                          pplObjTypeNames[stk[PARSE_polygon_pointlist].objType]);
        ppl_error(&c->errcontext, ERR_TYPE, -1, -1, msg);
        return 1;
    }
    list *ptListObj = (list *) stk[PARSE_polygon_pointlist].auxil;
    const int Npts = ppl_listLen(ptListObj);
    double *ptList = (double *) malloc(2 * Npts * sizeof(double));
    // Failure to allocate memory is reported as an error
    if (ptList == NULL) {
        ppl_error(&c->errcontext, ERR_MEMORY, -1, -1, "Out of memory (J).");
        return 1;
    }
    // A polygon needs at least two points
    if (Npts < 2) {
        ppl_snprintfTrunc(msg, sizeof(msg), "A minimum of two points are required to specify the outline of a polygon.");
        goto fail;
    }
    // Read each point, which may be a vector or a list of two numbers, with units of length or dimensionless (in
    // centimetres)
    for (int i = 0; i < Npts; i++) {
        double x, y;
        const pplObj *item = (pplObj *) ppl_listGetItem(ptListObj, i);
        // A point given as a vector
        if (item->objType == PPLOBJ_VEC) {
            const pplVector *v = (pplVector *) item->auxil;
            const int l = v->v->size;
            double m = 1;
            if (item->dimensionless) m = 0.01;
            // Dimensionless positions are in centimetres; otherwise they must be lengths
            else {
                int p;
                for (p = 0; p < UNITS_MAX_BASEUNITS; p++)
                    // Check the units are those of length
                    if (item->exponent[p] != (p == UNIT_LENGTH)) {
                        p = -1;
                        break;
                    }
                // Report a position with the wrong units
                if (p < 0) {
                    ppl_snprintfTrunc(msg, sizeof(msg),
                           "Point %d of polygon should have specified as a position vector; supplied position had wrong units.",
                           i + 1);
                    goto fail;
                }
            }
            // The vector must have two components
            if (l != 2) {
                ppl_snprintfTrunc(msg, sizeof(msg),
                       "Point %d of polygon should have specified as a two-component position vector; supplied vector had %d components.",
                       i + 1, l);
                goto fail;
            }
            x = gsl_vector_get(v->v, 0) * m;
            y = gsl_vector_get(v->v, 1) * m;
        } else if (item->objType == PPLOBJ_LIST) {
            int p;
            double m[2] = {1, 1}; // The scaling of each coordinate, which may differ if only one has units
            list *l = (list *) item->auxil;
            pplObj *xo[2];
            // A point given as a list must have two items
            if (ppl_listLen(l) != 2) {
                ppl_snprintfTrunc(msg, sizeof(msg),
                       "Point %d of polygon should have specified as a two-component position vector; supplied vector had %d components.",
                       i + 1, ppl_listLen(l));
                goto fail;
            }
            // Each coordinate must be a real number
            for (int j = 0; j < 2; j++) {
                xo[j] = (pplObj *) ppl_listGetItem(l, j);
                // The coordinate must be a number
                if (xo[j]->objType != PPLOBJ_NUM) {
                    ppl_snprintfTrunc(msg, sizeof(msg),
                           "Point %d of polygon should have specified as a position vector; supplied object had type <%s>.",
                           i + 1, pplObjTypeNames[xo[j]->objType]);
                    goto fail;
                }
                // The coordinate must be real
                if (xo[j]->flagComplex) {
                    ppl_snprintfTrunc(msg, sizeof(msg),
                           "Point %d of polygon should have specified as a position vector; supplied object was complex.",
                           i + 1);
                    goto fail;
                }
                if (xo[j]->dimensionless) m[j] = 0.01;
                // Dimensionless coordinates are in centimetres; otherwise they must be lengths
                else {
                    for (p = 0; p < UNITS_MAX_BASEUNITS; p++)
                        // The exponent of every base unit must be zero, except length, which must be one
                        if (xo[j]->exponent[p] != (p == UNIT_LENGTH)) {
                            p = -1;
                            break;
                        }
                    // Report a coordinate with the wrong units
                    if (p < 0) {
                        ppl_snprintfTrunc(msg, sizeof(msg),
                               "Point %d of polygon should have specified as a position vector; supplied position had wrong units.",
                               i + 1);
                        goto fail;
                    }
                }
            }
            x = xo[0]->real * m[0];
            y = xo[1]->real * m[1];
        } else {
            ppl_snprintfTrunc(
                    msg, sizeof(msg),
                    "Point %d of polygon should have specified as a vector or a list; supplied object was of type <%s>.",
                    i + 1, pplObjTypeNames[item->objType]);
        fail:
            ppl_error(&c->errcontext, ERR_TYPE, -1, -1, msg);
            free(ptList);
            ptList = NULL;
            return 1;
        }
        ptList[2 * i] = x;
        ptList[2 * i + 1] = y;
    }

    // Add this polygon to the linked list which decribes the canvas
    if (canvas_itemlist_add(c, stk, CANVAS_POLYGON, &ptr, &id, 0)) { return 1; }
    ptr->NpolygonPoints = Npts;
    ptr->polygonPoints = ptList;

    // Read in color and linewidth information, if available
    ppl_withWordsFromDict(c, in, pl, PARSE_TABLE_polygon_, 0, &ptr->with_data);

    // Redisplay the canvas as required
    return canvas_redisplay(c, iterDepth, id, "Polygon");
}

//! ppl_directive_text - Implement the text command, which adds a text label to the multiplot canvas
//! \param [in] c - The Pyxplot context
//! \param [in] pl - The compiled command line, used to report errors
//! \param [in] in - The parser output for the command, containing the values of its parameters
//! \param [in] interactive - Flag indicating whether the session is interactive, i.e. attached to a terminal
//! \param [in] iterDepth - The depth of recursion, used to prevent infinite recursion
//! \return Zero on success, or one on failure

int ppl_directive_text(ppl_context *c, parserLine *pl, parserOutput *in, const int interactive, const int iterDepth) {
    // Variables for creating the item
    pplObj *stk = in->stk;
    canvas_item *ptr;
    int id;

    // Look up the position of the text item
    const double x = stk[PARSE_text_p].real;
    const int gotX = (stk[PARSE_text_p].objType == PPLOBJ_NUM);
    const double y = stk[PARSE_text_p + 1].real;
    const int gotY = (stk[PARSE_text_p + 1].objType == PPLOBJ_NUM);
    const double gap = stk[PARSE_text_gap].real;
    const int gotGap = (stk[PARSE_text_gap].objType == PPLOBJ_NUM);
    const double ang = stk[PARSE_text_rotation].real;
    const int gotAng = (stk[PARSE_text_rotation].objType == PPLOBJ_NUM);

    // Read the string which we are to render
    char *tempstr = (char *) stk[PARSE_text_string].auxil;
    char *text = (char *) malloc(strlen(tempstr) + 1);
    // Failure to allocate memory is reported as an error
    if (text == NULL) {
        ppl_error(&c->errcontext, ERR_MEMORY, -1, -1, "Out of memory (L).");
        return 1;
    }
    strcpy(text, tempstr);

    // Add the item to the canvas
    if (canvas_itemlist_add(c, stk, CANVAS_TEXT, &ptr, &id, 0)) {
        free(text);
        text = NULL;
        return 1;
    }

    // Check for halign or valign modifiers
    tempstr = (char *) stk[PARSE_text_halign].auxil;
    int gotTempstr = (stk[PARSE_text_halign].objType == PPLOBJ_STR);
    if (gotTempstr)
        ptr->settings.TextHAlign = ppl_fetchSettingByName(&c->errcontext, tempstr, SW_HALIGN_INT, SW_HALIGN_STR);
    tempstr = (char *) stk[PARSE_text_valign].auxil;
    gotTempstr = (stk[PARSE_text_valign].objType == PPLOBJ_STR);
    if (gotTempstr)
        ptr->settings.TextVAlign = ppl_fetchSettingByName(&c->errcontext, tempstr, SW_VALIGN_INT, SW_VALIGN_STR);

    // Store each property which was given
    ptr->xpos = gotX ? x : c->set->graph_current.OriginX.real;
    // The y position
    ptr->ypos = gotY ? y : c->set->graph_current.OriginY.real;
    // The gap between the text and its position
    ptr->xpos2 = gotGap ? gap : 0.0;
    // The rotation
    ptr->rotation = gotAng ? ang : 0.0;
    ptr->text = text;

    // Read in color information, if available
    ppl_withWordsFromDict(c, in, pl, PARSE_TABLE_text_, 0, &ptr->with_data);

    // Redisplay the canvas as required
    return canvas_redisplay(c, iterDepth, id, "Text item");
}

//! ppl_directive_image - Implement the image command, which adds a bitmap image to the multiplot canvas
//! \param [in] c - The Pyxplot context
//! \param [in] pl - The compiled command line, used to report errors
//! \param [in] in - The parser output for the command, containing the values of its parameters
//! \param [in] interactive - Flag indicating whether the session is interactive, i.e. attached to a terminal
//! \param [in] iterDepth - The depth of recursion, used to prevent infinite recursion
//! \return Zero on success, or one on failure

int ppl_directive_image(ppl_context *c, const parserLine *pl, const parserOutput *in, const int interactive,
                        const int iterDepth) {
    pplObj *stk = in->stk;
    canvas_item *ptr;
    int id;
    if (canvas_addImage(c, stk, CANVAS_IMAGE, PARSE_image_filename, PARSE_image_p, PARSE_image_rotation,
                        PARSE_image_width, PARSE_image_height, &ptr, &id))
        return 1;
    // Smooth the image when it is scaled, and ignore any transparency in the image, if requested
    ptr->smooth = (stk[PARSE_image_smooth].objType == PPLOBJ_STR);
    ptr->NoTransparency = (stk[PARSE_image_notrans].objType == PPLOBJ_STR);
    // A transparent color, given by red, green and blue components between 0 and 1
    ptr->CustomTransparency = (stk[PARSE_image_colorR].objType == PPLOBJ_NUM);
    if (ptr->CustomTransparency) {
        ptr->TransColR = ppl_max(ppl_min((int) floor(stk[PARSE_image_colorR].real * 255), 255), 0);
        ptr->TransColG = ppl_max(ppl_min((int) floor(stk[PARSE_image_colorG].real * 255), 255), 0);
        ptr->TransColB = ppl_max(ppl_min((int) floor(stk[PARSE_image_colorB].real * 255), 255), 0);
    }

    // Redisplay the canvas as required
    return canvas_redisplay(c, iterDepth, id, "Bitmap image");
}


//! ppl_getPlotFname - Look up the Nth filename matching a wildcard given in a plot command, and store it in a plot
//! item descriptor
//! \param [in] c - The Pyxplot context
//! \param [in] in - The filename, which may contain wildcards. The special filenames "", "-" and "--" match only
//! once.
//! \param [in] wildcardMatchNumber - The number of the match to return, counting from zero
//! \param [out] out - The plot item descriptor in which to store the filename
//! \return Zero on success, or one if there are fewer than <wildcardMatchNumber>+1 matches or an error occurred

static int ppl_getPlotFname(ppl_context *c, const char *in, int wildcardMatchNumber, canvas_plotdesc *out) {
    // Variables for expanding the wildcard
    char msg[PPL_MSG_LENGTH];
    char escaped[FNAME_LENGTH];
    wordexp_t wordExp;
    glob_t globData;
    out->function = 0;
    out->NFunctions = -1;
    out->functions = NULL;
    out->vectors = NULL;
    if (wildcardMatchNumber < 0) wildcardMatchNumber = 0;
    int C = wildcardMatchNumber;
    if ((strcmp(in, "") == 0) || (strcmp(in, "-") == 0) || (strcmp(in, "--") == 0)) // special filenames match once only
    {
        if (wildcardMatchNumber > 0) return 1;
        out->filename = (char *) malloc(4);
        // Failure to allocate memory is reported as an error
        if (out->filename == NULL) {
            ppl_error(&c->errcontext, ERR_MEMORY, -1, -1, "Out of memory (P).");
            return 1;
        }
        strcpy(out->filename, in);
        return 0;
    }
    // Escape spaces, and other special characters, in the filename before passing it to wordexp
    ppl_strEscapeFilename(in, escaped, FNAME_LENGTH);
    // Expand ~ and environment variables in the filename
    if ((wordexp(escaped, &wordExp, 0) != 0) || (wordExp.we_wordc <= 0)) {
        ppl_snprintfTrunc(msg, sizeof(msg), "Could not open file '%s'.", in);
        ppl_error(&c->errcontext, ERR_FILE, -1, -1, msg);
        return 1;
    }
    // Find the requested match of the wildcards among the files matching each word of the expanded filename
    for (int i = 0; i < wordExp.we_wordc; i++) {
        // A word which matches no files
        if ((glob(wordExp.we_wordv[i], 0, NULL, &globData) != 0) || ((i == 0) && (globData.gl_pathc == 0))) {
            // Report it on the first pass only
            if (wildcardMatchNumber == 0) {
                ppl_snprintfTrunc(msg, sizeof(msg), "Could not open file '%s'.", in);
                ppl_error(&c->errcontext, ERR_FILE, -1, -1, msg);
            }
            return 1;
        }
        // Count past the matches of this word
        if (C >= globData.gl_pathc) {
            C -= globData.gl_pathc;
            globfree(&globData);
            continue;
        }
        out->filename = (char *) malloc(strlen(globData.gl_pathv[C]) + 1);
        // Failure to allocate memory is reported as an error
        if (out->filename == NULL) {
            ppl_error(&c->errcontext, ERR_MEMORY, -1, -1, "Out of memory (Q).");
            return 1;
        }
        strcpy(out->filename, globData.gl_pathv[C]);
        globfree(&globData);
        wordfree(&wordExp);
        return 0;
    }
    wordfree(&wordExp);
    // Report that no file matched, on the first pass only
    if (wildcardMatchNumber == 0) {
        ppl_snprintfTrunc(msg, sizeof(msg), "Could not open file '%s'.", in);
        ppl_error(&c->errcontext, ERR_FILE, -1, -1, msg);
    }
    return 1;
}

//! ppl_getPlotData - Read the description of one item in a plot or piechart command (a data file or list of
//! functions, with modifiers such as "using", "every" and "with"), and append a plot item descriptor to a canvas item
//! \param [in] c - The Pyxplot context
//! \param [in] pl - The compiled command line, used to report errors
//! \param [in] in - The parser output for the command
//! \param [in|out] ci - The canvas item to which to append the plot item
//! \param [in] ptab - Table mapping parser variable indices onto positions in <in->stk>
//! \param [in] stkbase - Offset to add to positions in <in->stk> to find this plot item's parameters
//! \param [in] wildcardMatchNumber - For data files given as wildcards, the number of the matching file to use
//! \param [in] iterDepth - The depth of recursion, used to prevent infinite recursion
//! \param [in] dataSpool - Data supplied inline after the command, if any
//! \param [in] NExpectIn - The number of data columns expected, or zero or less to determine this from the plot
//! style
//! \return Zero on success, or one on failure

static int ppl_getPlotData(ppl_context *c, parserLine *pl, parserOutput *in, canvas_item *ci, const int *ptab,
                           int stkbase, const int wildcardMatchNumber, const int iterDepth, parserLine **dataSpool,
                           const int NExpectIn) {
    char msg[PPL_MSG_LENGTH];
    pplObj *stk = in->stk;
    canvas_plotdesc **plotItemPtr = &ci->plotitems;
    canvas_plotdesc *new = NULL;
    while (*plotItemPtr != NULL) plotItemPtr = &(*plotItemPtr)->next; // Find end of list of plot items

    // Malloc a structure to hold this plot item
    new = (canvas_plotdesc *) malloc(sizeof(canvas_plotdesc));
    // Failure to allocate memory is reported as an error
    if (new == NULL) {
        ppl_error(&c->errcontext, ERR_MEMORY, -1, -1, "Out of memory (R).");
        return 1;
    }
    memset((void *) new, 0, sizeof(canvas_plotdesc));
    new->filename = NULL;
    new->PersistentDataTable = NULL;
    ppl_withWordsZero(c, &new->ww);
    ppl_withWordsZero(c, &new->ww_final);

    // Test for expression list or filename
    {
        const int pos1 = ptab[PARSE_INDEX_expression_list] + stkbase;
        const int pos2 = ptab[PARSE_INDEX_filename] + stkbase;
        if ((pos1 > 0) && (stk[pos1].objType == PPLOBJ_NUM)) // we have been passed a list of expressions
        {
            const int stkLevelOld = c->stackPtr;
            int pos = pos1;
            int Nexprs = 0, i;
            while (stk[pos].objType == PPLOBJ_NUM) // count number of expressions
            {
                pos = (int) round(stk[pos].real);
                if (pos <= 0) break;
                Nexprs++;
            }
            // There must be at least one expression
            if (Nexprs < 1) {
                ppl_error(&c->errcontext, ERR_SYNTAX, -1, -1, "Fewer than one expression was supplied to evaluate.");
                free(new);
                new = NULL;
                return 1;
            }
            pplExpr **exprList = (pplExpr **) ppl_memAlloc(Nexprs * sizeof(pplExpr *));
            // Failure to allocate memory is reported as an error
            if (exprList == NULL) {
                ppl_error(&c->errcontext, ERR_MEMORY, -1, -1, "Out of memory (S).");
                free(new);
                new = NULL;
                return 1;
            }
            // Collect the expressions from the linked list on the parser stack
            for (i = 0, pos = pos1; stk[pos].objType == PPLOBJ_NUM; i++) {
                pos = (int) round(stk[pos].real);
                if (pos <= 0) break;
                exprList[i] = (pplExpr *) stk[pos + ptab[PARSE_INDEX_expression]].auxil;
            }

            // A single expression which evaluates to a string is a filename; expressions which evaluate to vectors
            // supply vectors of data; others are functions to sample
            const pplObj *first = ppl_expEval(c, exprList[0], &i, 0, iterDepth);
            if ((!c->errStat.status) && (first->objType == PPLOBJ_STR) &&
                (Nexprs == 1)) // If we have a single expression that evaluates to a string, it's a filename
            {
                char *datafile = (char *) first->auxil;
                const int status = ppl_getPlotFname(c, datafile, wildcardMatchNumber, new);
                ppl_stackClean(c, stkLevelOld); // Discard anything left on the stack before giving up
                if (status) return 1;
            } else if ((!c->errStat.status) && (first->objType == PPLOBJ_VEC)) {
                const int stkLevelOld = c->stackPtr;
                const gsl_vector *v = ((pplVector *) first->auxil)->v;
                const int l = v->size;
                int j;
                pplObj *vecs = (pplObj *) ppl_memAlloc(Nexprs * sizeof(pplObj));
                // Failure to allocate memory is reported as an error
                if (vecs == NULL) {
                    ppl_error(&c->errcontext, ERR_MEMORY, -1, -1, "Out of memory (T).");
                    free(new);
                    new = NULL;
                    return 1;
                }
                // Evaluate each expression, which must be a vector of the same length as the first
                for (i = 0; i < Nexprs; i++) {
                    pplObj *obj = ppl_expEval(c, exprList[i], &j, 0, iterDepth);
                    // Report a failure to evaluate the expression
                    if (c->errStat.status) {
                        ppl_snprintfTrunc(c->errStat.errBuff, sizeof(c->errStat.errBuff),
                                          "Could not evaluate vector expressions.");
                        ppl_tbAddLine(c, pl, ERR_NUMERICAL, 0, "");
                        ppl_tbWrite(c);
                        ppl_tbClear(c);
                        for (j = 0; j < i; j++) ppl_garbageObject(vecs + j);
                        ppl_stackClean(c, stkLevelOld); // Discard anything left on the stack before giving up
                        free(new);
                        new = NULL;
                        return 1;
                    }
                    // The expression must evaluate to a vector
                    if (obj->objType != PPLOBJ_VEC) {
                        ppl_snprintfTrunc(
                                msg, sizeof(msg),
                                "Vector data supplied to other columns, but columns %d evaluated to an object of type <%s>.",
                                i + 1, pplObjTypeNames[obj->objType]);
                        ppl_error(&c->errcontext, ERR_TYPE, -1, -1, msg);
                        for (j = 0; j < i; j++) ppl_garbageObject(vecs + j);
                        ppl_stackClean(c, stkLevelOld); // Discard anything left on the stack before giving up
                        free(new);
                        new = NULL;
                        return 1;
                    }
                    const int l2 = ((pplVector *) first->auxil)->v->size;
                    // All the vectors must have the same length
                    if (l != l2) {
                        ppl_snprintfTrunc(
                                msg, sizeof(msg),
                                "Data supplied as a list of vectors, but they have varying lengths, including %d (vector %d) and %d (vector %d).",
                                l, 1, l2, i + 1);
                        ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1, msg);
                        for (j = 0; j < i; j++) ppl_garbageObject(vecs + j);
                        ppl_stackClean(c, stkLevelOld); // Discard anything left on the stack before giving up
                        free(new);
                        new = NULL;
                        return 1;
                    }
                    pplObjCpy(vecs + i, obj, 0, 0, 1);
                    vecs[i].refCount = 1;
                    ppl_stackClean(c, stkLevelOld); // Discard the expression's value, now that it has been copied
                }
                // Store the vectors, on the first pass only
                if (wildcardMatchNumber <= 0) {
                    new->function = 0;
                    new->NFunctions = Nexprs;
                    new->vectors = (pplObj *) malloc(Nexprs * sizeof(pplObj));
                    new->functions = (pplExpr **) malloc(Nexprs * sizeof(pplExpr *));
                    // Failure to allocate memory is reported as an error
                    if ((new->vectors == NULL) || (new->functions == NULL)) {
                        ppl_error(&c->errcontext, ERR_MEMORY, -1, -1, "Out of memory (U).");
                        for (i = 0; i < Nexprs; i++) ppl_garbageObject(vecs + i);
                        free(new);
                        new = NULL;
                        return 1;
                    }
                    memcpy(new->vectors, vecs, Nexprs * sizeof(pplObj));
                    for (i = 0; i < Nexprs; i++) new->functions[i] = pplExpr_cpy(exprList[i]);
                } else {
                    for (i = 0; i < Nexprs; i++) ppl_garbageObject(vecs + i);
                    free(new);
                    new = NULL;
                    return 1;
                }
            } else {
                ppl_stackClean(c, stkLevelOld); // Discard anything left on the stack
                ppl_tbClear(c);
                // Store copies of the functions, on the first pass only
                if (wildcardMatchNumber <= 0) {
                    new->function = 1;
                    new->NFunctions = Nexprs;
                    new->functions = (pplExpr **) malloc(Nexprs * sizeof(pplExpr *));
                    new->vectors = NULL;
                    // Failure to allocate memory is reported as an error
                    if (new->functions == NULL) {
                        ppl_error(&c->errcontext, ERR_MEMORY, -1, -1, "Out of memory (V).");
                        free(new);
                        new = NULL;
                        return 1;
                    }
                    for (i = 0; i < Nexprs; i++) new->functions[i] = pplExpr_cpy(exprList[i]);
                } else {
                    free(new);
                    new = NULL;
                    return 1;
                }
            }
        } else if ((pos2 > 0) && (stk[pos2].objType == PPLOBJ_STR)) // we have been passed a filename
        {
            char *filename = (char *) stk[pos2].auxil;
            const int status = ppl_getPlotFname(c, filename, wildcardMatchNumber, new);
            if (status) return 1;
        } else {
            ppl_snprintfTrunc(msg, sizeof(msg), "Could not find any expressions to evaluate.");
            ppl_error(&c->errcontext, ERR_INTERNAL, -1, -1, msg);
            free(new);
            new = NULL;
            return 1;
        }
    }

    // Read parametric flag
    new->parametric =
            ((ptab[PARSE_INDEX_parametric] > 0) && (stk[stkbase + ptab[PARSE_INDEX_parametric]].objType == PPLOBJ_STR));

    // Read T and V ranges
    new->TRangeSet = ((ptab[PARSE_INDEX_tmin] > 0) && (stk[stkbase + ptab[PARSE_INDEX_tmin]].objType != PPLOBJ_ZOM));
    new->VRangeSet = ((ptab[PARSE_INDEX_vmin] > 0) && (stk[stkbase + ptab[PARSE_INDEX_vmin]].objType != PPLOBJ_ZOM));

    // The range of t for a parametric plot, if given
    if (new->TRangeSet) {
        new->Tmin = stk[stkbase + ptab[PARSE_INDEX_tmin]];
        new->Tmax = stk[stkbase + ptab[PARSE_INDEX_tmax]];
        // The limits must be finite, and have the same units
        if (!gsl_finite(new->Tmin.real)) {
            ppl_snprintfTrunc(msg, sizeof(msg), "Lower limit specified for parameter t is not finite.");
            ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1, msg);
            new->TRangeSet = 0;
        } else if (!gsl_finite(new->Tmax.real)) {
            ppl_snprintfTrunc(msg, sizeof(msg), "Upper limit specified for parameter t is not finite.");
            ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1, msg);
            new->TRangeSet = 0;
        } else if (!ppl_unitsDimEqual(&new->Tmin, &new->Tmax)) {
            ppl_snprintfTrunc(
                    msg, sizeof(msg),
                    "Upper and lower limits specified for parameter t have conflicting physical units of <%s> and <%s>.",
                    ppl_printUnit(c, &new->Tmin, NULL, NULL, 0, 1, 0),
                    ppl_printUnit(c, &new->Tmax, NULL, NULL, 1, 1, 0));
            ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1, msg);
            new->TRangeSet = 0;
        }
    }

    // The range of v for a parametric plot, if given
    if (new->VRangeSet) {
        new->Vmin = stk[stkbase + ptab[PARSE_INDEX_vmin]];
        new->Vmax = stk[stkbase + ptab[PARSE_INDEX_vmax]];
        // The limits must be finite, and have the same units
        if (!gsl_finite(new->Vmin.real)) {
            ppl_snprintfTrunc(msg, sizeof(msg), "Lower limit specified for parameter v is not finite.");
            ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1, msg);
            new->VRangeSet = 0;
        } else if (!gsl_finite(new->Vmax.real)) {
            ppl_snprintfTrunc(msg, sizeof(msg), "Upper limit specified for parameter v is not finite.");
            ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1, msg);
            new->VRangeSet = 0;
        } else if (!ppl_unitsDimEqual(&new->Vmin, &new->Vmax)) {
            ppl_snprintfTrunc(
                    msg, sizeof(msg),
                    "Upper and lower limits specified for parameter v have conflicting physical units of <%s> and <%s>.",
                    ppl_printUnit(c, &new->Vmin, NULL, NULL, 0, 1, 0),
                    ppl_printUnit(c, &new->Vmax, NULL, NULL, 1, 1, 0));
            ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1, msg);
            new->VRangeSet = 0;
        }
    }

    // Read axes
    new->axis1set = new->axis2set = new->axis3set = 0;
    new->axis1 = new->axis2 = new->axis3 = 1;
    new->axis1xyz = 0;
    new->axis2xyz = 1;
    new->axis3xyz = 2;

    // The axes to plot against, if given
    if (ptab[PARSE_INDEX_axis_1] > 0) {
        const int got1 = (stk[stkbase + ptab[PARSE_INDEX_axis_1]].objType == PPLOBJ_NUM);
        const int xyz1 = got1 ? ((int) round(stk[stkbase + ptab[PARSE_INDEX_axis_1]].exponent[0])) : -1;
        const int n1 = got1 ? ((int) round(stk[stkbase + ptab[PARSE_INDEX_axis_1]].real)) : -1;
        const int got2 = (stk[stkbase + ptab[PARSE_INDEX_axis_2]].objType == PPLOBJ_NUM);
        const int xyz2 = got2 ? ((int) round(stk[stkbase + ptab[PARSE_INDEX_axis_2]].exponent[0])) : -1;
        const int n2 = got2 ? ((int) round(stk[stkbase + ptab[PARSE_INDEX_axis_2]].real)) : -1;
        const int got3 = (stk[stkbase + ptab[PARSE_INDEX_axis_3]].objType == PPLOBJ_NUM);
        const int xyz3 = got3 ? ((int) round(stk[stkbase + ptab[PARSE_INDEX_axis_3]].exponent[0])) : -1;
        const int n3 = got3 ? ((int) round(stk[stkbase + ptab[PARSE_INDEX_axis_3]].real)) : -1;
        // The first axis
        if (got1) {
            new->axis1set = 1;
            new->axis1xyz = xyz1;
            new->axis1 = n1;
        }
        // The second axis
        if (got2) {
            new->axis2set = 1;
            new->axis2xyz = xyz2;
            new->axis2 = n2;
        }
        // The third axis
        if (got3) {
            new->axis3set = 1;
            new->axis3xyz = xyz3;
            new->axis3 = n3;
        }
    }

    // Read using fields
    {
        int Nusing = 0, i = 0;
        int hadNonNullUsingItem = 0, hadNullUsingItem = 0;
        int pos = ptab[PARSE_INDEX_using_list] + stkbase;
        const int o = ptab[PARSE_INDEX_using_item];

        // Count the using items
        if (o > 0) {
            // Walk the linked list of using items on the parser stack
            while (stk[pos].objType == PPLOBJ_NUM) {
                pos = (int) round(stk[pos].real);
                if (pos <= 0) break;
                // There is a fixed limit on the number of using items
                if (Nusing >= USING_ITEMS_MAX) {
                    ppl_snprintfTrunc(msg, sizeof(msg), "Too many using items; maximum of %d are allowed.",
                                      USING_ITEMS_MAX);
                    ppl_error(&c->errcontext, ERR_SYNTAX, -1, -1, msg);
                    free(new);
                    new = NULL;
                    return 1;
                }
                if (stk[pos + o].objType == PPLOBJ_EXP) hadNonNullUsingItem = 1;
                else hadNullUsingItem = 1;
                Nusing++;
            }
            if ((!hadNonNullUsingItem) && (Nusing == 1))
                Nusing = 0; // If we've only had one using item, and it was blank, this is a parser abberation
            // Otherwise, none of the using items may be blank
            if ((Nusing > 0) && hadNullUsingItem) {
                ppl_error(&c->errcontext, ERR_SYNTAX, -1, -1, "Blank item in the using list.");
                free(new);
                new = NULL;
                return 1;
            }
            new->NUsing = Nusing;
            // Store copies of the using items, with room for extra items needed by style modifiers
            if (Nusing < 1) {
                new->UsingList = NULL;
            } else {
                new->UsingList = (pplExpr **) malloc(
                        (Nusing + 8) *
                        sizeof(pplExpr *)); // we may add some more using items later; leave room for eight
                // Failure to allocate memory is reported as an error
                if (new->UsingList == NULL) {
                    ppl_error(&c->errcontext, ERR_MEMORY, -1, -1, "Out of memory (W).");
                    free(new);
                    new = NULL;
                    return 1;
                }
                pos = ptab[PARSE_INDEX_using_list] + stkbase;
                // Copy each using item
                while (stk[pos].objType == PPLOBJ_NUM) {
                    pos = (int) round(stk[pos].real);
                    if (pos <= 0) break;
                    if (stk[pos + o].objType == PPLOBJ_EXP)
                        new->UsingList[i] = pplExpr_cpy((pplExpr *) stk[pos + o].auxil);
                    else new->UsingList[i] = NULL;
                    i++;
                }
            }
        }
    }

    // Read data label
    new->label = NULL;
    // The label expression, if given
    if (ptab[PARSE_INDEX_label] > 0) {
        pplObj *o = &stk[stkbase + ptab[PARSE_INDEX_label]];
        // The label must be an expression
        new->label = (o->objType != PPLOBJ_EXP) ? NULL : pplExpr_cpy((pplExpr *) o->auxil);
    }

    // Read continuous flag
    new->ContinuitySet = 0;
    new->continuity = DATAFILE_CONTINUOUS;
    // Whether the data are continuous or discontinuous, if specified
    if (ptab[PARSE_INDEX_continuous] > 0) {
        // Continuous data
        if (stk[stkbase + ptab[PARSE_INDEX_continuous]].objType == PPLOBJ_STR) {
            new->ContinuitySet = 1;
            new->continuity = DATAFILE_CONTINUOUS;
        }
        // Discontinuous data
        if (stk[stkbase + ptab[PARSE_INDEX_discontinuous]].objType == PPLOBJ_STR) {
            new->ContinuitySet = 1;
            new->continuity = DATAFILE_DISCONTINUOUS;
        }
    }

    // Read title/notitle setting
    new->NoTitleSet = new->TitleSet = 0;
    new->title = NULL;
    // The title of the dataset, or notitle
    if (ptab[PARSE_INDEX_title] > 0) {
        const pplObj *o1 = &stk[stkbase + ptab[PARSE_INDEX_notitle]];
        pplObj *o2 = &stk[stkbase + ptab[PARSE_INDEX_title]];
        // notitle suppresses the dataset's entry in the legend
        if (o1->objType == PPLOBJ_STR) {
            new->NoTitleSet = 1;
            new->TitleSet = 0;
            new->title = NULL;
        } else if (o2->objType == PPLOBJ_STR) {
            new->NoTitleSet = 0;
            new->title = (char *) malloc(strlen((char *) o2->auxil) + 1);
            new->TitleSet = (new->title != NULL);
            if (new->TitleSet) strcpy(new->title, (char *) o2->auxil);
        }
    }

    // Read index field
    {
        const int p1 = ptab[PARSE_INDEX_index];
        const int p2 = ptab[PARSE_INDEX_use_rows];
        const int p3 = ptab[PARSE_INDEX_use_columns];
        // The index modifier
        if ((p1 > 0) && (stk[stkbase + p1].objType == PPLOBJ_NUM)) {
            new->IndexSet = 1;
            new->index = (int) round(stk[stkbase + p1].real);
        } else {
            new->IndexSet = 0;
            new->index = -1;
        }
        // Read the data in rows rather than columns
        if ((p2 > 0) && (stk[stkbase + p2].objType == PPLOBJ_STR)) {
            new->UsingRowCols = DATAFILE_ROW;
        } else if ((p3 > 0) && (stk[stkbase + p3].objType == PPLOBJ_STR)) {
            new->UsingRowCols = DATAFILE_COL;
        } else {
            new->UsingRowCols = DATAFILE_COL;
        }
    }

    // Read every fields
    new->EverySet = 0;
    new->EveryList[0] = new->EveryList[1] = 1;
    new->EveryList[2] = new->EveryList[3] = new->EveryList[4] = new->EveryList[5] = -1;
    // The every modifier
    if (ptab[PARSE_INDEX_every_list] > 0) {
        int Nevery = 0;
        int pos = ptab[PARSE_INDEX_every_list] + stkbase;
        const int o = ptab[PARSE_INDEX_every_item];
        // Read each item of the every modifier
        while (stk[pos].objType == PPLOBJ_NUM) {
            pos = (int) round(stk[pos].real);
            if (pos <= 0) break;
            // There may be no more than six items
            if (Nevery >= 6) {
                ppl_warning(&c->errcontext, ERR_SYNTAX,
                            "More than six numbers supplied to the every modifier -- trailing entries ignored.");
                break;
            }
            long x = (long) round(stk[pos + o].real);
            if ((stk[pos + o].objType == PPLOBJ_NUM) && (x > new->EveryList[Nevery])) new->EveryList[Nevery] = x;
            new->EverySet = ++Nevery;
        }
    }

    // Read select criterion
    {
        const int p = ptab[PARSE_INDEX_select_criterion];
        if ((p > 0) && (stk[stkbase + p].objType == PPLOBJ_EXP))
            new->SelectCriterion = pplExpr_cpy((pplExpr *) stk[stkbase + p].auxil);
        else new->SelectCriterion = NULL;
    }

    // Read withWords
    ppl_withWordsFromDict(c, in, pl, ptab, stkbase, &new->ww);

    // If reading data from pipe, read and store it now
    if ((new->filename != NULL) && ((strcmp(new->filename, "-") == 0) || (strcmp(new->filename, "--") == 0))) {
        int status = 0, errCount = DATAFILE_NERRS, nObjs = 0;
        int NUsing = new->NUsing;
        unsigned char autoUsingList = 0;
        const int linespoints = new->ww.USElinespoints
                ? new->ww.linespoints
                : (ci->settings.dataStyle.USElinespoints ? ci->settings.dataStyle.linespoints : SW_STYLE_POINTS);
        int NExpect =
                (NExpectIn > 0) ? NExpectIn : eps_plot_styles_NDataColumns(&c->errcontext, linespoints, ci->ThreeDim);
        char *errbuff = (char *) malloc(LSTR_LENGTH);

        // Check that the number of using items suits the plot style
        pplExpr **UsingList = (pplExpr **) malloc((USING_ITEMS_MAX + 8) * sizeof(pplExpr *));
        // Failure to allocate memory is reported as an error
        if ((errbuff == NULL) || (UsingList == NULL)) {
            ppl_error(&c->errcontext, ERR_MEMORY, -1, -1, "Out of memory (X).");
            free(new);
            new = NULL;
            return 1;
        }

        if (NUsing > 0) memcpy(UsingList, new->UsingList, NUsing * sizeof(pplExpr *)); // UsingList may be NULL
        new->ww.linespoints =
                linespoints; // Fix plot style, so that number of expected columns doesn't later change with DataStyle
        new->ww.USElinespoints = 1;

        // Color maps can take 3,4,5 or 6 columns of data
        if (linespoints == SW_STYLE_COLORMAP) {
            const int listlen = NUsing;
            if ((listlen >= 3) && (listlen <= 6)) NExpect = listlen;
        }

        // Add any using items needed by style modifiers
        if (eps_plot_AddUsingItemsForWithWords(c, &new->ww, &NExpect, &autoUsingList, &UsingList, &NUsing, &nObjs,
                                               errbuff)) {
            free(new);
            new = NULL;
            ppl_error(&c->errcontext, ERR_GENERIC, -1, -1, errbuff);
            free(errbuff);
            errbuff = NULL;
            free(UsingList);
            UsingList = NULL;
            return 1;
        } // Add extra using items for, e.g. "linewidth $3".
        // The number of using items must match the number of columns the style needs
        if (NExpect != NUsing) {
            ppl_snprintfTrunc(
                    msg, sizeof(msg),
                    "The supplied using ... clause contains the wrong number of items. We need %d columns of data, but %d have been supplied.",
                    NExpect, NUsing);
            ppl_error(&c->errcontext, ERR_SYNTAX, -1, -1, msg);
            free(errbuff);
            errbuff = NULL;
            free(UsingList);
            UsingList = NULL;
            return 1;
        }
        ppldata_fromFile(c, &new->PersistentDataTable, new->filename, 0, NULL, dataSpool, new->index, UsingList,
                         autoUsingList, NExpect, nObjs, new->label, new->SelectCriterion, NULL, new->UsingRowCols,
                         new->EveryList, new->continuity, 1, &status, errbuff, &errCount, iterDepth);
        free(errbuff);
        errbuff = NULL;
        free(UsingList);
        UsingList = NULL;
    }


    // Store plot item
    *plotItemPtr = new;
    return 0;
}

//! ppl_directive_piechart - Implement the piechart command, which adds a pie chart to the multiplot canvas
//! \param [in] c - The Pyxplot context
//! \param [in] pl - The compiled command line, used to report errors
//! \param [in] in - The parser output for the command, containing the values of its parameters
//! \param [in] interactive - Flag indicating whether the session is interactive, i.e. attached to a terminal
//! \param [in] iterDepth - The depth of recursion, used to prevent infinite recursion
//! \return Zero on success, or one on failure

int ppl_directive_piechart(ppl_context *c, parserLine *pl, parserOutput *in, const int interactive,
                           const int iterDepth) {
    pplObj *stk = in->stk;
    parserLine *spool = NULL, **dataSpool = &spool;
    canvas_item *ptr;
    int id;

    // Add this piechart to the linked list which decribes the canvas
    if (canvas_itemlist_add(c, stk, CANVAS_PIE, &ptr, &id, 0)) { return 1; }

    // Look up format string
    if (stk[PARSE_piechart_format_string].objType == PPLOBJ_EXP)
        ptr->format = pplExpr_cpy((pplExpr *) stk[PARSE_piechart_format_string].auxil);
    else ptr->format = NULL;

    // Look up label position
    if (stk[PARSE_piechart_piekeypos].objType == PPLOBJ_STR) {
        char *i = (char *) stk[PARSE_piechart_piekeypos].auxil;
        ptr->ArrowType = ppl_fetchSettingByName(&c->errcontext, i, SW_PIEKEYPOS_INT, SW_PIEKEYPOS_STR);
    } else {
        ptr->ArrowType = SW_PIEKEYPOS_AUTO;
    }

    // Look up data spool
    if (stk[PARSE_piechart_data].objType == PPLOBJ_BYT) {
        spool = (parserLine *) stk[PARSE_piechart_data].auxil;
        if (spool != NULL) spool = spool->next; // first line is command line
    }

    // Fetch options in common with the plot command
    const int status = ppl_getPlotData(c, pl, in, ptr, PARSE_TABLE_piechart_, 0, 0, iterDepth, dataSpool, 1);
    // Give up if the data description could not be read
    if (status) {
        canvas_delete(c, id);
        return 1;
    }

    // Redisplay the canvas as required
    return canvas_redisplay(c, iterDepth, id, "Piechart");
}

//! ppl_directive_plot - Implement the plot and replot commands, which add a graph to the multiplot canvas, or add
//! further plot items to the most recent graph
//! \param [in] c - The Pyxplot context
//! \param [in] pl - The compiled command line, used to report errors
//! \param [in] in - The parser output for the command, containing the values of its parameters
//! \param [in] interactive - Flag indicating whether the session is interactive, i.e. attached to a terminal
//! \param [in] iterDepth - The depth of recursion, used to prevent infinite recursion
//! \param [in] replot - If true, implement the replot command rather than the plot command
//! \return Zero on success, or one on failure

int ppl_directive_plot(ppl_context *c, parserLine *pl, parserOutput *in, const int interactive, const int iterDepth,
                       const int replot) {
    char msg[PPL_MSG_LENGTH];
    pplObj *stk = in->stk;
    canvas_item *ptr = NULL;
    parserLine *spool = NULL, **dataSpool = &spool;
    const canvas_itemlist *canvas_items = c->canvas_items;
    int id;

    // If replotting, find a plot item to append plot items onto
    if (replot) {
        const int gotEditNo = (stk[PARSE_replot_editno].objType == PPLOBJ_NUM);
        const int editNo = gotEditNo ? ((int) round(stk[PARSE_replot_editno].real)) : c->replotFocus;
        // replot adds to the previous plot, or to the plot with the item number given
        if (canvas_items != NULL) {
            ptr = canvas_items->first;
            while ((ptr != NULL) && (ptr->id != editNo)) ptr = ptr->next;
        }
        // Report that there is no plot to add to
        if ((ptr == NULL) || (ptr->type != CANVAS_PLOT)) {
            ppl_snprintfTrunc(msg, sizeof(msg), "No plot found to replot.");
            ppl_error(&c->errcontext, ERR_GENERIC, -1, -1, msg);
            return 1;
        }
        id = editNo;
    } else {
        // Add this plot to the linked list which decribes the canvas
        if (canvas_itemlist_add(c, stk, CANVAS_PLOT, &ptr, &id, 0)) { return 1; }
    }
    c->replotFocus = id;

    // Copy graph settings and axes to this plot structure. Do this every time that the replot command is called
    ppl_withWordsDestroy(c, &ptr->settings.dataStyle); // First free the old set of settings which we'd stored
    ppl_withWordsDestroy(c, &ptr->settings.funcStyle);
    pplExpr_free(ptr->settings.ColMapExpr);
    ptr->settings.ColMapExpr = NULL;
    pplExpr_free(ptr->settings.MaskExpr);
    ptr->settings.MaskExpr = NULL;
    pplExpr_free(ptr->settings.c1format);
    ptr->settings.c1format = NULL;
    // Free the old x axes
    if (ptr->XAxes != NULL) {
        for (int i = 0; i < MAX_AXES; i++) pplaxis_destroy(c, &(ptr->XAxes[i]));
        free(ptr->XAxes);
        ptr->XAxes = NULL;
    }
    // Free the old y axes
    if (ptr->YAxes != NULL) {
        for (int i = 0; i < MAX_AXES; i++) pplaxis_destroy(c, &(ptr->YAxes[i]));
        free(ptr->YAxes);
        ptr->YAxes = NULL;
    }
    // Free the old z axes
    if (ptr->ZAxes != NULL) {
        for (int i = 0; i < MAX_AXES; i++) pplaxis_destroy(c, &(ptr->ZAxes[i]));
        free(ptr->ZAxes);
        ptr->ZAxes = NULL;
    }
    pplarrow_list_destroy(c, &ptr->arrow_list);
    ppllabel_list_destroy(c, &ptr->label_list);
    ptr->settings = c->set->graph_current;
    ptr->settings.ColMapExpr = pplExpr_cpy(c->set->graph_current.ColMapExpr);
    ptr->settings.MaskExpr = pplExpr_cpy(c->set->graph_current.MaskExpr);
    ptr->settings.c1format = pplExpr_cpy(c->set->graph_current.c1format);
    ppl_withWordsCpy(c, &ptr->settings.dataStyle, &c->set->graph_current.dataStyle);
    ppl_withWordsCpy(c, &ptr->settings.funcStyle, &c->set->graph_current.funcStyle);
    ptr->XAxes = (pplset_axis *) malloc(MAX_AXES * sizeof(pplset_axis));
    ptr->YAxes = (pplset_axis *) malloc(MAX_AXES * sizeof(pplset_axis));
    ptr->ZAxes = (pplset_axis *) malloc(MAX_AXES * sizeof(pplset_axis));
    // Report a failure to allocate memory, freeing any axes which were allocated
    if ((ptr->XAxes == NULL) || (ptr->YAxes == NULL) || (ptr->ZAxes == NULL)) {
        ppl_error(&c->errcontext, ERR_MEMORY, -1, -1, "Out of memory (0).");
        // Free the x axes
        free(ptr->XAxes);
        ptr->XAxes = NULL;
        // Free the y axes
        free(ptr->YAxes);
        ptr->YAxes = NULL;
        // Free the z axes
        free(ptr->ZAxes);
        ptr->ZAxes = NULL;
        return 1;
    } else {
        for (int i = 0; i < MAX_AXES; i++) pplaxis_copy(c, &(ptr->XAxes[i]), &(c->set->XAxes[i]));
        for (int i = 0; i < MAX_AXES; i++) pplaxis_copy(c, &(ptr->YAxes[i]), &(c->set->YAxes[i]));
        for (int i = 0; i < MAX_AXES; i++) pplaxis_copy(c, &(ptr->ZAxes[i]), &(c->set->ZAxes[i]));
    }
    pplarrow_list_copy(c, &ptr->arrow_list, &c->set->pplarrow_list);
    ppllabel_list_copy(c, &ptr->label_list, &c->set->ppllabel_list);
    canvas_item_setCalendar(c, ptr);

    // Check whether 3d or 2d plot
    if (!replot) {
        ptr->ThreeDim = (stk[PARSE_replot_threedim].objType == PPLOBJ_STR); // Set 3d flag
    }

    // Read data range
    {
        int nr = 0;
        int pos = PARSE_replot_0range_list;
        const int o1 = PARSE_replot_min_0range_list;
        const int o2 = PARSE_replot_max_0range_list;
        const int o3 = PARSE_replot_minauto_0range_list;
        const int o4 = PARSE_replot_maxauto_0range_list;
        canvas_plotrange **rangePtr = &ptr->plotranges;
        // Read each range, e.g. [0:1], adding it to those of any plot being replotted
        while (stk[pos].objType == PPLOBJ_NUM) {
            pos = (int) round(stk[pos].real);
            if (pos <= 0) break;
            // There is a fixed limit on the number of ranges
            if (nr >= USING_ITEMS_MAX) {
                ppl_snprintfTrunc(c->errStat.errBuff, sizeof(c->errStat.errBuff),
                                  "Too many ranges specified; a maximum of %d are allowed.", USING_ITEMS_MAX);
                ppl_tbAddLine(c, pl, ERR_SYNTAX, 0, "");
                canvas_delete(c, id);
                return 1;
            }
            if (readRange(c, pl, in->stkCharPos[pos + PARSE_replot_min_0range_list], rangePtr, nr, &stk[pos + o1],
                          &stk[pos + o2], (stk[pos + o3].objType == PPLOBJ_STR),
                          (stk[pos + o4].objType == PPLOBJ_STR))) {
                canvas_delete(c, id);
                return 1;
            }
            rangePtr = &(*rangePtr)->next;
            nr++;
        }
    }

    // Look up data spool
    if (stk[PARSE_replot_data].objType == PPLOBJ_BYT) {
        spool = (parserLine *) stk[PARSE_replot_data].auxil;
        if (spool != NULL) spool = spool->next; // first line is command line
    }

    // Read list of plotted items
    {
        int pos = PARSE_replot_0plot_list;
        // Walk the linked list of datasets on the parser stack
        while (stk[pos].objType == PPLOBJ_NUM) {
            pos = (int) round(stk[pos].real);
            if (pos <= 0) break;

            // Check that axes are correctly specified
            {
                const int got1 = (stk[pos + PARSE_replot_axis_1_0plot_list].objType == PPLOBJ_NUM);
                const int xyz1 = got1 ? ((int) round(stk[pos + PARSE_replot_axis_1_0plot_list].exponent[0])) : -1;
                //int n1 = got1?((int)round(stk[pos+PARSE_replot_axis_1_0plot_list].real       )):-1;
                const int got2 = (stk[pos + PARSE_replot_axis_2_0plot_list].objType == PPLOBJ_NUM);
                const int xyz2 = got2 ? ((int) round(stk[pos + PARSE_replot_axis_2_0plot_list].exponent[0])) : -1;
                //int n2 = got2?((int)round(stk[pos+PARSE_replot_axis_2_0plot_list].real       )):-1;
                const int got3 = (stk[pos + PARSE_replot_axis_3_0plot_list].objType == PPLOBJ_NUM);
                const int xyz3 = got3 ? ((int) round(stk[pos + PARSE_replot_axis_3_0plot_list].exponent[0])) : -1;
                //int n3 = got3?((int)round(stk[pos+PARSE_replot_axis_3_0plot_list].real       )):-1;
                if (got1 || got2 || got3) {
                    msg[0] = '\0';
                    if ((!ptr->ThreeDim) && (!(got1 && got2 && !got3)))
                        ppl_snprintfTrunc(
                                msg, sizeof(msg),
                                "The axes clause in the plot command must contain two perpendicular axes to produce a two-dimensional plot.");
                    else if (ptr->ThreeDim && (!(got1 && got2 && got3)))
                        ppl_snprintfTrunc(
                                msg, sizeof(msg),
                                "The axes clause in the plot command must contain three perpendicular axes to produce a three-dimensional plot.");
                    else if (((!ptr->ThreeDim) && (((xyz1 != 0) && (xyz2 != 0)) || ((xyz1 != 1) && (xyz2 != 1)))) ||
                             ((ptr->ThreeDim) && ((xyz1 == xyz2) || (xyz2 == xyz3))))
                        ppl_snprintfTrunc(msg, sizeof(msg),
                                          "The axes clause in the plot command may not list multiple parallel axes.");
                    // Report any problems with the axes clause
                    if (msg[0] != '\0') {
                        ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1, msg);
                        canvas_delete(c, id);
                        return 1;
                    }
                }
            }

            // Loop over wildcard matches
            for (int w = 0;; w++) {
                const int status =
                        ppl_getPlotData(c, pl, in, ptr, PARSE_TABLE_replot_, pos, w, iterDepth, dataSpool, -1);
                // Give up if the description cannot be read; a later wildcard match which fails just means there are no
                // more files
                if (status) {
                    // The first match failed
                    if (w == 0) {
                        canvas_delete(c, id);
                        return 1;
                    } else {
                        break;
                    }
                }
            }
        }
    }

    // Redisplay the canvas as required
    return canvas_redisplay(c, iterDepth, id, "Plot");
}
