// set.c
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

// Implements the set and unset commands, which change Pyxplot's settings, either the current settings or those of an
// existing multiplot item. Each setting is handled by its own branch of a long if/else chain, keyed on the name of the
// setting; unset restores a setting to its default value, which is either built in or read from a configuration file at
// startup. Changing an axis between linear and logarithmic, or changing its units, discards any ticks set on it, since
// these would no longer make sense.

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <limits.h>
#include <math.h>
#include <ctype.h>

#include <gsl/gsl_math.h>

#include "commands/set.h"
#include "coreUtils/errorReport.h"

#include "coreUtils/dict.h"
#include "coreUtils/memAlloc.h"
#include "coreUtils/list.h"

#include "defaultObjs/moduleRandom.h"

#include "expressions/expCompile_fns.h"
#include "expressions/traceback_fns.h"

#include "parser/cmdList.h"
#include "parser/parser.h"

#include "settings/arrows_fns.h"
#include "settings/axes_fns.h"
#include "settings/colors.h"
#include "settings/epsColors.h"
#include "settings/labels_fns.h"
#include "settings/papersizes.h"
#include "settings/settings.h"
#include "settings/settingTypes.h"
#include "settings/textConstants.h"
#include "settings/withWords_fns.h"

#include "stringTools/asciidouble.h"

#include "userspace/context.h"
#include "userspace/garbageCollector.h"
#include "userspace/pplObj_fns.h"
#include "userspace/pplObjFunc.h"
#include "userspace/pplObjPrint.h"
#include "userspace/unitsArithmetic.h"
#include "userspace/unitsDisp.h"

#include "canvasItems.h"
#include "children.h"
#include "pplConstants.h"


//! tics_rm - Free the list of manually-specified tick positions and labels stored in a tick descriptor
//! \param [in|out] a - The tick descriptor

static void tics_rm(pplset_tics *a) {
    a->tickMinSet = a->tickMaxSet = a->tickStepSet = 0;
    // Free the tick positions
    free(a->tickList);
    a->tickList = NULL;
    // Free the tick labels, which form a NULL-terminated list
    if (a->tickStrs != NULL) {
        // Free each label
        for (int i = 0; a->tickStrs[i] != NULL; i++) {
            free(a->tickStrs[i]);
            a->tickStrs[i] = NULL;
        }
        free(a->tickStrs);
        a->tickStrs = NULL;
    }
}

//! tics_cp - Make a deep copy of a tick descriptor, including its list of manually-specified tick positions and
//! labels
//! \param [out] o - The copy
//! \param [in] i - The tick descriptor to copy

static void tics_cp(pplset_tics *o, pplset_tics *i) {
    *o = *i;
    if (i->tickList != NULL) {
        int l;
        for (l = 0; i->tickStrs[l] != NULL; l++);
        o->tickList = (double *) malloc((l + 1) * sizeof(double));
        o->tickStrs = (char **) malloc((l + 1) * sizeof(char *));
        // If memory could not be allocated, leave the copy with no tick list
        if ((o->tickList == NULL) || (o->tickStrs == NULL)) {
            o->tickList = NULL;
            o->tickStrs = NULL;
            return;
        }
        memcpy(o->tickList, i->tickList, (l + 1) * sizeof(double));
        // Copy each tick label
        for (int j = 0; j < l; j++) {
            o->tickStrs[j] = (char *) malloc(strlen(i->tickStrs[j]) + 1);
            // If memory could not be allocated, abandon the copy
            if (o->tickStrs[j] == NULL) {
                o->tickList = NULL;
                o->tickStrs = NULL;
                return;
            }
            strcpy(o->tickStrs[j], i->tickStrs[j]);
        }
    }
}


//! setAutoscaleAxis - Implement set autoscale (or unset autoscale) for one axis
//! \param [in] c - The Pyxplot context
//! \param [in] xa - The x axes of the graph
//! \param [in] ya - The y axes of the graph
//! \param [in] za - The z axes of the graph
//! \param [in] direction - Which axis: 0 for x, 1 for y, 2 for z
//! \param [in] n - The number of the axis
//! \param [in] set - True for set autoscale; false for unset autoscale
//! \param [in] setAll - True if the command applies to all axes, in which case disabled axes are not enabled

static void setAutoscaleAxis(const ppl_context *c, pplset_axis *xa, pplset_axis *ya, pplset_axis *za, const int direction,
                             const int n, const int set, const int setAll) {
    pplset_axis *a, *ad;
    // Point to the axis, and to its default settings
    if (direction == 1) {
        a = &ya[n];
        ad = &c->set->YAxesDefault[n];
    } else if (direction == 2) {
        a = &za[n];
        ad = &c->set->ZAxesDefault[n];
    } else {
        a = &xa[n];
        ad = &c->set->XAxesDefault[n];
    }
    // "set autoscale" enables the axis and makes its range automatic; unless it was named explicitly, only axes already
    // enabled are affected. "unset autoscale" restores the default range
    if (set && ((!setAll) || (a->enabled))) {
        a->enabled = 1;
        a->MinSet = SW_BOOL_FALSE;
        a->MaxSet = SW_BOOL_FALSE;
    } else {
        a->MinSet = ad->MinSet;
        a->MaxSet = ad->MaxSet;
    }
    a->min = ad->min;
    a->max = ad->max;
}

//! getAxisLog - Find the setting which determines whether an axis is logarithmic. For an axis linked to another
//! axis, this is the setting of the axis at the end of the chain of links (unless that axis is disabled, or is on
//! another canvas item, in which case the axis's own setting is used, after being reset to linear).
//! \param [in] c - The Pyxplot context
//! \param [in] axis - The axis
//! \param [in] useDefaults - If true, follow links to the default axes, rather than to <xa>, <ya> and <za>
//! \param [in] xa - The x axes of the graph
//! \param [in] ya - The y axes of the graph
//! \param [in] za - The z axes of the graph
//! \return Pointer to the setting which determines whether the axis is logarithmic

static int *getAxisLog(const ppl_context *c, pplset_axis *axis, const int useDefaults, pplset_axis *xa, pplset_axis *ya,
                       pplset_axis *za) {
    pplset_axis *ai = axis;
    int count = 0, *out = &ai->log;
    while ((ai->linked) && (count < 100)) { // Limit the length of chains of links, in case they are circular
        // An axis linked to an axis of another multiplot item takes its own logscale setting
        if (ai->LinkedAxisCanvasID > 0) {
            out = &axis->log;
            *out = 0;
        }
        // Follow the link to the axis it is linked to, among the current or the default axes
        if (!useDefaults) {
            if (ai->LinkedAxisToXYZ == 0) ai = xa + ai->LinkedAxisToNum;
            else if (ai->LinkedAxisToXYZ == 1) ai = ya + ai->LinkedAxisToNum;
            else ai = za + ai->LinkedAxisToNum;
        } else {
            if (ai->LinkedAxisToXYZ == 0) ai = c->set->XAxesDefault + ai->LinkedAxisToNum;
            else if (ai->LinkedAxisToXYZ == 1) ai = c->set->YAxesDefault + ai->LinkedAxisToNum;
            else ai = c->set->ZAxesDefault + ai->LinkedAxisToNum;
        }
        count++;
        // A link to a disabled axis is broken, so the axis takes its own logscale setting
        if (!ai->enabled) {
            out = &axis->log;
            *out = 0;
            break;
        }
        out = &ai->log;
    }
    return out;
}

//! setNoTicks - Remove all ticks from an axis, by giving it an empty list of tick positions
//! \param [in,out] t - The tick settings

static void setNoTicks(pplset_tics *t) {
    tics_rm(t);
    t->tickList = (double *) malloc(sizeof(double));
    t->tickStrs = (char **) malloc(sizeof(char *));
    // If memory runs out, the axis is left with automatic ticks
    if ((t->tickList == NULL) || (t->tickStrs == NULL)) {
        tics_rm(t);
        return;
    }
    t->tickStrs[0] = NULL;
}

//! unsetTicks - Implement unset xtics (and similar) for one axis, removing its tick settings and restoring their
//! default values (if the axis's physical units match those of the default axis)
//! \param [in,out] a - The axis
//! \param [in] ad - The default settings of the axis
//! \param [in] minorOnly - If true, only reset the minor ticks

static void unsetTicks(pplset_axis *a, pplset_axis *ad, const int minorOnly) {
    const int unitsMatch = ppl_unitsDimEqual(&a->unit, &ad->unit);
    // Unless only the minor ticks are affected, reset the major ticks to their defaults
    if (!minorOnly) {
        tics_rm(&a->tics);
        if (unitsMatch) tics_cp(&a->tics, &ad->tics);
    }
    tics_rm(&a->ticsM);
    if (unitsMatch) tics_cp(&a->ticsM, &ad->ticsM);
}

//! setTicks - Implement the parts of the set xtics command (and similar) which set where ticks are placed
//! \param [in] c - The Pyxplot context
//! \param [in] command - The parser output stack of the command
//! \param [in] ptab - The table of the positions of the command's parameters in <command>
//! \param [in] cmd - The name of the command, e.g. "xtics", used in error messages
//! \param [in,out] t - The tick settings to change
//! \param [in] tOther - The other set of ticks on the same axis (minor if <t> is major, or vice versa)
//! \param [in] unit - The physical unit of the axis
//! \param [in] unitSet - True if the axis has a range set, whose units the tick positions must match
//! \param [in] amLog - True if the axis is logarithmic
//! \return Zero on success, or nonzero if an error was reported

static int setTicks(ppl_context *c, pplObj *command, const int *ptab, const char *cmd, pplset_tics *t,
                    pplset_tics *tOther, pplObj *unit, const int unitSet, const int amLog) {
    char msg[PPL_MSG_LENGTH];
    const int gotAuto =
            ((ptab[PARSE_INDEX_autofreq] > 0) && (command[ptab[PARSE_INDEX_autofreq]].objType == PPLOBJ_STR));
    const int gotRange = ((ptab[PARSE_INDEX_start] > 0) && (command[ptab[PARSE_INDEX_start]].objType == PPLOBJ_NUM));
    const int gotList =
            ((ptab[PARSE_INDEX_got_list] > 0) && (command[ptab[PARSE_INDEX_got_list]].objType == PPLOBJ_STR));
    // Set the direction of the ticks, if given
    if ((ptab[PARSE_INDEX_dir] > 0) && (command[ptab[PARSE_INDEX_dir]].objType == PPLOBJ_STR)) {
        t->tickDir = ppl_fetchSettingByName(&c->errcontext, (char *) command[ptab[PARSE_INDEX_dir]].auxil,
                                            SW_TICDIR_INT, SW_TICDIR_STR);
    }
    if (gotAuto || gotRange || gotList) tics_rm(t);
    // Ticks at regular intervals: start, increment and end, any of which may be omitted
    if (gotRange) {
        int gotStart = ((ptab[PARSE_INDEX_start] > 0) && (command[ptab[PARSE_INDEX_start]].objType == PPLOBJ_NUM));
        int gotIncr =
                ((ptab[PARSE_INDEX_increment] > 0) && (command[ptab[PARSE_INDEX_increment]].objType == PPLOBJ_NUM));
        int gotEnd = ((ptab[PARSE_INDEX_end] > 0) && (command[ptab[PARSE_INDEX_end]].objType == PPLOBJ_NUM));
        const pplObj *objstart = &command[ptab[PARSE_INDEX_start]];
        const pplObj *objincr = &command[ptab[PARSE_INDEX_increment]];
        const pplObj *objend = &command[ptab[PARSE_INDEX_end]];
        const double start = objstart->real;
        double incr = objincr->real;
        const double end = objend->real;
        // If only one value is given, it is the increment, starting from zero
        if (!gotIncr) {
            objincr = objstart;
            incr = start;
            gotIncr = 1;
            gotStart = 0;
        } /* if only one number given, it is increment */

        // The start and increment must have the same units, except on logarithmic axes, where the increment is a factor
        if ((gotStart && gotIncr && !amLog) && (!ppl_unitsDimEqual(objstart, objincr))) {
            ppl_snprintfTrunc(
                    msg, sizeof(msg),
                    "Start value for axis ticks has conflicting units with step size. Units of the start value are <%s>; units of the step size are <%s>.",
                    ppl_printUnit(c, objstart, NULL, NULL, 0, 1, 0), ppl_printUnit(c, objincr, NULL, NULL, 1, 1, 0));
            ppl_error(&c->errcontext, ERR_UNIT, -1, -1, msg);
            return 1;
        }
        // The start and end must have the same units
        if ((gotStart && gotEnd) && (!ppl_unitsDimEqual(objstart, objend))) {
            ppl_snprintfTrunc(
                    msg, sizeof(msg),
                    "Start value for axis ticks has conflicting units with end value. Units of the start value are <%s>; units of the end value are <%s>.",
                    ppl_printUnit(c, objstart, NULL, NULL, 0, 1, 0), ppl_printUnit(c, objend, NULL, NULL, 1, 1, 0));
            ppl_error(&c->errcontext, ERR_UNIT, -1, -1, msg);
            return 1;
        }
        // On logarithmic axes, the increment is a dimensionless factor
        if (amLog && (!objincr->dimensionless)) {
            ppl_snprintfTrunc(
                    msg, sizeof(msg),
                    "Invalid step size for axis ticks. On a log axis, step size should be a dimensionless multiplier; supplied step size has units of <%s>.",
                    ppl_printUnit(c, objincr, NULL, NULL, 0, 1, 0));
            ppl_error(&c->errcontext, ERR_UNIT, -1, -1, msg);
            return 1;
        }
        // The start must be finite
        if (gotStart && (!gsl_finite(start))) {
            ppl_snprintfTrunc(msg, sizeof(msg), "Invalid starting value for axis ticks. Value supplied is not finite.");
            ppl_error(&c->errcontext, ERR_GENERIC, -1, -1, msg);
            return 1;
        }
        // The increment must be finite
        if (gotIncr && (!gsl_finite(incr))) {
            ppl_snprintfTrunc(msg, sizeof(msg), "Invalid step size for axis ticks. Value supplied is not finite.");
            ppl_error(&c->errcontext, ERR_GENERIC, -1, -1, msg);
            return 1;
        }
        // The end must be finite
        if (gotEnd && (!gsl_finite(end))) {
            ppl_snprintfTrunc(msg, sizeof(msg), "Invalid end value for axis ticks. Value supplied is not finite.");
            ppl_error(&c->errcontext, ERR_GENERIC, -1, -1, msg);
            return 1;
        }
        // Check that the tick positions have the same units as the axis
        if ((!amLog) || (gotStart)) {
            const pplObj *o = amLog ? objstart : objincr;
            // If the axis has a fixed range, the ticks must have the same units as it
            if ((unitSet) && (!ppl_unitsDimEqual(o, unit))) {
                ppl_snprintfTrunc(
                        msg, sizeof(msg),
                        "Tick positions supplied to the '%s' command have units of <%s>, which conflicts with the axis range which has units of <%s>.",
                        cmd, ppl_printUnit(c, o, NULL, NULL, 0, 1, 0), ppl_printUnit(c, unit, NULL, NULL, 1, 1, 0));
                ppl_error(&c->errcontext, ERR_UNIT, -1, -1, msg);
                return 1;
            }
            // If the units of the axis change, the other set of ticks (major or minor) no longer applies
            if (!ppl_unitsDimEqual(o, unit)) {
                tics_rm(tOther);
                (*unit) = *o;
            }
        }

        // Store the tick positions
        if ((t->tickMinSet = gotStart)) t->tickMin = start;
        if ((t->tickStepSet = gotIncr)) t->tickStep = incr;
        if ((t->tickMaxSet = gotEnd)) t->tickMax = end;
    } else if (gotList) {
        int pos = ptab[PARSE_INDEX_0tick_list];
        const int x = ptab[PARSE_INDEX_x];
        const int lab = ptab[PARSE_INDEX_label];
        int i = 0;
        const pplObj *first = NULL;

        // Check every item in a list of tick positions, each optionally with a label
        while (command[pos].objType == PPLOBJ_NUM) {
            pos = (int) round(command[pos].real);
            if (pos <= 0) break;
            const pplObj *ox = &command[pos + x];
            const pplObj *ol = &command[pos + lab];
            if ((ox->objType == PPLOBJ_STR) &&
                ((ol->objType == PPLOBJ_NUM) || (ol->objType == PPLOBJ_BOOL) || (ol->objType == PPLOBJ_DATE))) {
                const pplObj *tmp = ol;
                ol = ox;
                ox = tmp;
            }
            // Tick positions must be numbers or dates
            if ((ox->objType != PPLOBJ_NUM) && (ox->objType != PPLOBJ_DATE)) {
                ppl_snprintfTrunc(msg, sizeof(msg),
                                  "Ticks can only be set at numeric values; supplied value is of type <%s>.",
                                  pplObjTypeNames[ox->objType]);
                ppl_error(&c->errcontext, ERR_TYPE, -1, -1, msg);
                return 1;
            }
            // Tick labels must be strings
            if ((ol->objType != PPLOBJ_ZOM) && (ol->objType != PPLOBJ_STR)) {
                ppl_snprintfTrunc(msg, sizeof(msg), "Ticks labels must be strings; supplied value is of type <%s>.",
                                  pplObjTypeNames[ol->objType]);
                ppl_error(&c->errcontext, ERR_TYPE, -1, -1, msg);
                return 1;
            }
            // Tick positions must be finite
            if (!gsl_finite(ox->real)) {
                ppl_snprintfTrunc(msg, sizeof(msg),
                                  "Ticks can only be set at finite numeric values; supplied value is not finite.");
                ppl_error(&c->errcontext, ERR_TYPE, -1, -1, msg);
                return 1;
            }
            // Tick positions must be real
            if (ox->flagComplex) {
                ppl_snprintfTrunc(msg, sizeof(msg),
                                  "Ticks can only be set at real numeric values; supplied value is complex.");
                ppl_error(&c->errcontext, ERR_TYPE, -1, -1, msg);
                return 1;
            }
            // The first tick sets the units of the list; all others must match it
            if (i == 0) {
                first = ox;
                // If the axis has a fixed range, the ticks must have the same units as it
                if ((unitSet) && (!ppl_unitsDimEqual(first, unit))) {
                    ppl_snprintfTrunc(
                            msg, sizeof(msg),
                            "Tick positions supplied to the '%s' command have units of <%s>, which conflicts with the axis range which has units of <%s>.",
                            cmd, ppl_printUnit(c, first, NULL, NULL, 0, 1, 0),
                            ppl_printUnit(c, unit, NULL, NULL, 1, 1, 0));
                    ppl_error(&c->errcontext, ERR_UNIT, -1, -1, msg);
                    return 1;
                }
                // If the units of the axis change, the other set of ticks (major or minor) no longer applies
                if (!ppl_unitsDimEqual(first, unit)) {
                    tics_rm(tOther);
                    (*unit) = *first;
                    // Dates are treated as unix times, which are numbers without units
                    if (first->objType == PPLOBJ_DATE) pplObjNum(unit, 0, 0, 0);
                }
            } else if (!ppl_unitsDimEqual(first, ox)) {
                ppl_snprintfTrunc(
                        msg, sizeof(msg),
                        "Tick positions supplied to the '%s' command must all have the same physical units; supplied list has multiple units, including <%s> and <%s>.",
                        cmd, ppl_printUnit(c, first, NULL, NULL, 0, 1, 0), ppl_printUnit(c, ox, NULL, NULL, 1, 1, 0));
                ppl_error(&c->errcontext, ERR_UNIT, -1, -1, msg);
                return 1;
            }
            i++;
        }
        t->tickList = (double *) malloc((i + 1) * sizeof(double));
        // The labels are a NULL-terminated list, so it is zeroed, keeping it terminated if a label cannot be allocated
        t->tickStrs = (char **) calloc(i + 1, sizeof(char *));
        // Failure to allocate memory is reported as an error
        if ((t->tickList == NULL) || (t->tickStrs == NULL)) {
            tics_rm(t);
            ppl_error(&c->errcontext, ERR_MEMORY, -1, -1, "Out of memory.");
            return 1;
        }
        pos = ptab[PARSE_INDEX_0tick_list];
        i = 0;
        // Store each tick position and its label
        while (command[pos].objType == PPLOBJ_NUM) {
            pos = (int) round(command[pos].real);
            if (pos <= 0) break;
            const pplObj *ox = &command[pos + x];
            const pplObj *ol = &command[pos + lab];
            // The parser may return the position and label in either order
            if (ox->objType == PPLOBJ_STR) {
                const pplObj *tmp = ol;
                ol = ox;
                ox = tmp;
            }
            t->tickList[i] = ox->real;
            const char *label = (ol->objType == PPLOBJ_STR) ? ((char *) ol->auxil) : ("\xFF");
            t->tickStrs[i] = (char *) malloc(strlen(label) + 1);
            // Failure to allocate memory is reported as an error
            if (t->tickStrs[i] == NULL) {
                tics_rm(t);
                ppl_snprintfTrunc(msg, sizeof(msg), "Out of memory.");
                ppl_error(&c->errcontext, ERR_MEMORY, -1, -1, msg);
                return 1;
            }
            strcpy(t->tickStrs[i], label);
            i++;
        }
        t->tickStrs[i] = NULL;
    }
    return 0;
}

//! ppl_directive_set - Implement the set and unset commands, which change Pyxplot's settings
//! \param [in] c - The Pyxplot context
//! \param [in] pl - The compiled command line, used to report errors
//! \param [in] in - The parser output for the command, containing the values of its parameters
//! \param [in] interactive - Flag indicating whether the session is interactive, i.e. attached to a terminal

void ppl_directive_set(ppl_context *c, parserLine *pl, parserOutput *in, const int interactive) {
    // Pointers to the settings to change, which belong to a multiplot item or to the current settings
    char msg[PPL_MSG_LENGTH];
    pplset_graph *sg;
    pplarrow_object **al;
    ppllabel_object **ll;
    pplset_axis *xa, *ya, *za;
    pplObj *command = in->stk;
    int i;
    const int gotEditNo = (command[PARSE_arc_editno].objType == PPLOBJ_NUM);

    // Change the current settings, or those of a multiplot item
    if (!gotEditNo) {
        sg = &c->set->graph_current;
        al = &c->set->pplarrow_list;
        ll = &c->set->ppllabel_list;
        xa = c->set->XAxes;
        ya = c->set->YAxes;
        za = c->set->ZAxes;
    } else {
        const canvas_itemlist *canvas_items = (canvas_itemlist *) c->canvas_items;
        const int editNo = (int) round(command[PARSE_arc_editno].real);

        // The multiplot item number must be valid
        if ((editNo < 1) || (editNo > MULTIPLOT_MAXINDEX) || (canvas_items == NULL)) {
            ppl_snprintfTrunc(msg, sizeof(msg), "No multiplot item with index %d.", editNo);
            ppl_error(&c->errcontext, ERR_GENERIC, -1, -1, msg);
            return;
        }
        canvas_item *ptr = canvas_items->first;
        while ((ptr != NULL) && (ptr->id != editNo)) ptr = ptr->next;
        // Report a multiplot item which does not exist
        if (ptr == NULL) {
            ppl_snprintfTrunc(msg, sizeof(msg), "No multiplot item with index %d.", editNo);
            ppl_error(&c->errcontext, ERR_GENERIC, -1, -1, msg);
            return;
        }

        // Use the multiplot item's settings
        sg = &(ptr->settings);
        al = &(ptr->arrow_list);
        ll = &(ptr->label_list);
        xa = ptr->XAxes;
        ya = ptr->YAxes;
        za = ptr->ZAxes;
        // Some multiplot items, such as text items, have no axes, arrows or labels
        if ((xa == NULL) || (ya == NULL) || (za == NULL)) {
            al = NULL;
            ll = NULL;
        } // Objects which do not store axes also do not store any text labels or arrows
    }

    // The command (set or unset), and the setting to change; each setting is handled in turn below
    const char *directive = (char *) command[PARSE_arc_directive].auxil;
    const char *setoption = (char *) command[PARSE_arc_set_option].auxil;
    const int strcmp_set = (strcmp(directive, "set") == 0);
    const int strcmp_unset = (strcmp(directive, "unset") == 0);

    if (strcmp_set && (strcmp(setoption, "arrow") == 0)) /* set arrow */
    {
        if (al != NULL) pplarrow_add(c, al, in, pl, PARSE_TABLE_set_arrow_);
    } else if (strcmp_unset && (strcmp(setoption, "arrow") == 0)) /* unset arrow */
    {
        if (al != NULL) pplarrow_unset(c, al, in, pl, PARSE_TABLE_unset_arrow_);
    } else if ((strcmp(setoption, "autoscale") == 0)) /* set autoscale | unset autoscale */
    {
        // Axis settings cannot be changed for multiplot items which have no axes
        if (!((xa == NULL) || (ya == NULL) || (za == NULL))) {
            const unsigned char set = strcmp_set;
            int pos = PARSE_set_autoscale_0axes;
            const unsigned char SetAll = (command[pos].objType != PPLOBJ_NUM);
            if (!SetAll)
                // Autoscale each axis named
                while (command[pos].objType == PPLOBJ_NUM) {
                    pos = (int) round(command[pos].real);
                    if (pos <= 0) break;
                    const int i = (int) round(command[pos + PARSE_set_autoscale_axis_0axes].real);
                    const int j = (int) round(command[pos + PARSE_set_autoscale_axis_0axes].exponent[0]);
                    setAutoscaleAxis(c, xa, ya, za, j, i, set, SetAll);
                }
            // With no axes named, autoscale all of them
            else {
                for (int j = 0; j < 2; j++)
                    for (int i = 0; i < MAX_AXES; i++) setAutoscaleAxis(c, xa, ya, za, j, i, set, SetAll);
            }
        }
    } else if (strcmp_set && (strcmp(setoption, "axis") == 0)) /* set axis */
    {
        int pos = PARSE_unset_axis_axes;
        // Set each axis named
        while (command[pos].objType == PPLOBJ_NUM) {
            pplset_axis *a, *ad;
            pos = (int) round(command[pos].real);
            if (pos <= 0) break;
            const int anum = (int) round(command[pos + PARSE_set_axis_axis_axes].real);
            const int i = (int) round(command[pos + PARSE_set_axis_axis_axes].exponent[0]);
            // Point to the axis, and to its default settings
            if (i == 1) {
                a = &ya[anum];
                ad = &c->set->YAxesDefault[anum];
            } else if (i == 2) {
                a = &za[anum];
                ad = &c->set->ZAxesDefault[anum];
            } else {
                a = &xa[anum];
                ad = &c->set->XAxesDefault[anum];
            }
            a->enabled = 1;
            if (command[PARSE_set_axis_invisible].objType == PPLOBJ_STR) a->invisible = 1;
            if (command[PARSE_set_axis_visible].objType == PPLOBJ_STR) a->invisible = 0;
            if (command[PARSE_set_axis_atzero].objType == PPLOBJ_STR) a->atzero = 1;
            if (command[PARSE_set_axis_notatzero].objType == PPLOBJ_STR) a->atzero = 0;
            if (command[PARSE_set_axis_linked].objType == PPLOBJ_STR) a->linked = 1;
            if (command[PARSE_set_axis_notlinked].objType == PPLOBJ_STR) a->linked = 0;
            // Set the orientation of x axes
            if (command[PARSE_set_axis_xorient].objType == PPLOBJ_STR) {
                if (i != 0)
                    ppl_warning(&c->errcontext, ERR_SYNTAX,
                                "Can only specify the positions 'top' or 'bottom' for x axes.");
                else a->topbottom = (strcmp((char *) command[PARSE_set_axis_xorient].auxil, "on") == 0);
            }
            // Set the orientation of y axes
            if (command[PARSE_set_axis_yorient].objType == PPLOBJ_STR) {
                if (i != 1)
                    ppl_warning(&c->errcontext, ERR_SYNTAX,
                                "Can only specify the positions 'left' and 'right' for y axes.");
                else a->topbottom = (strcmp((char *) command[PARSE_set_axis_yorient].auxil, "on") == 0);
            }
            // Set the orientation of z axes
            if (command[PARSE_set_axis_zorient].objType == PPLOBJ_STR) {
                if (i != 2)
                    ppl_warning(&c->errcontext, ERR_SYNTAX,
                                "Can only specify the positions 'front' and 'back' for z axes.");
                else a->topbottom = (strcmp((char *) command[PARSE_set_axis_zorient].auxil, "on") == 0);
            }
            if (command[PARSE_set_axis_mirror].objType == PPLOBJ_STR)
                a->MirrorType = ppl_fetchSettingByName(&c->errcontext, (char *) command[PARSE_set_axis_mirror].auxil,
                                                       SW_AXISMIRROR_INT, SW_AXISMIRROR_STR);
            if (command[PARSE_set_axis_axisdisp].objType == PPLOBJ_STR)
                a->ArrowType = ppl_fetchSettingByName(&c->errcontext, (char *) command[PARSE_set_axis_axisdisp].auxil,
                                                      SW_AXISDISP_INT, SW_AXISDISP_STR);
            // Link the axis to another axis, optionally of another multiplot item
            if (command[PARSE_set_axis_linkaxis].objType == PPLOBJ_NUM) {
                const int j = (int) round(command[PARSE_set_axis_linkaxis].real);
                // Free the old expression mapping between the linked axes
                if (a->linkusing != NULL) {
                    pplExpr_free((pplExpr *) a->linkusing);
                    a->linkusing = ad->linkusing;
                    if (a->linkusing != NULL) ((pplExpr *) a->linkusing)->refCount++;
                }
                a->LinkedAxisCanvasID = -1;
                a->LinkedAxisToNum = j;
                a->LinkedAxisToXYZ = (int) round(command[PARSE_set_axis_linkaxis].exponent[0]);
            }
            if (command[PARSE_set_axis_linktoid].objType == PPLOBJ_NUM) {
                a->LinkedAxisCanvasID = (int) round(command[PARSE_set_axis_linktoid].real);
            }
            // Store the expression mapping between the linked axes
            if (command[PARSE_set_axis_usingexp].objType == PPLOBJ_EXP) {
                // Free the old expression mapping between the linked axes
                if (a->linkusing != NULL) {
                    pplExpr_free((pplExpr *) a->linkusing);
                    a->linkusing = NULL;
                }
                a->linkusing = (void *) pplExpr_cpy((pplExpr *) command[PARSE_set_axis_usingexp].auxil);
            }
        }
    } else if (strcmp_unset && (strcmp(setoption, "axis") == 0)) /* unset axis */
    {
        int pos = PARSE_unset_axis_0axes;
        // With no axes named, remove all axes and restore the defaults
        if (command[pos].objType != PPLOBJ_NUM) {
            // Restore the default x axes
            for (int i = 0; i < MAX_AXES; i++) {
                pplaxis_destroy(c, &(xa[i]));
                pplaxis_copy(c, &(xa[i]), &(c->set->XAxesDefault[i]));
            }
            // Restore the default y axes
            for (int i = 0; i < MAX_AXES; i++) {
                pplaxis_destroy(c, &(ya[i]));
                pplaxis_copy(c, &(ya[i]), &(c->set->YAxesDefault[i]));
            }
            // Restore the default z axes
            for (int i = 0; i < MAX_AXES; i++) {
                pplaxis_destroy(c, &(za[i]));
                pplaxis_copy(c, &(za[i]), &(c->set->ZAxesDefault[i]));
            }
        } else {
            // Restore each axis named to its default
            while (command[pos].objType == PPLOBJ_NUM) {
                pos = (int) round(command[pos].real);
                if (pos <= 0) break;
                const int anum = (int) round(command[pos + PARSE_unset_axis_axis_axes].real);
                const int i = (int) round(command[pos + PARSE_unset_axis_axis_axes].exponent[0]);
                // Point to the axis
                if (i == 1) {
                    pplaxis_destroy(c, &(ya[anum]));
                    pplaxis_copy(c, &(ya[anum]), &(c->set->YAxesDefault[anum]));
                } else if (i == 2) {
                    pplaxis_destroy(c, &(za[anum]));
                    pplaxis_copy(c, &(za[anum]), &(c->set->ZAxesDefault[anum]));
                } else {
                    pplaxis_destroy(c, &(xa[anum]));
                    pplaxis_copy(c, &(xa[anum]), &(c->set->XAxesDefault[anum]));
                }
            }
        }
    } else if (strcmp_set && (strcmp(setoption, "axisunitstyle") == 0)) /* set axisunitstyle */
    {
        sg->AxisUnitStyle =
                ppl_fetchSettingByName(&c->errcontext, (char *) command[PARSE_set_axisunitstyle_unitstyle].auxil,
                                       SW_AXISUNITSTY_INT, SW_AXISUNITSTY_STR);
    } else if (strcmp_unset && (strcmp(setoption, "axisunitstyle") == 0)) /* unset axisunitstyle */
    {
        sg->AxisUnitStyle = c->set->graph_default.AxisUnitStyle;
    } else if (strcmp_set && (strcmp(setoption, "backup") == 0)) /* set backup */
    {
        c->set->term_current.backup = SW_ONOFF_ON;
    } else if (strcmp_unset && (strcmp(setoption, "backup") == 0)) /* unset backup */
    {
        c->set->term_current.backup = c->set->term_default.backup;
    } else if (strcmp_set && (strcmp(setoption, "bar") == 0)) /* set bar */
    {
        const double barsize = command[PARSE_set_bar_bar_size].real;
        const int gotbarsize = (command[PARSE_set_bar_bar_size].objType == PPLOBJ_NUM);
        const int gotlarge = (command[PARSE_set_bar_bar_size_large].objType == PPLOBJ_STR);
        const int gotsmall = (command[PARSE_set_bar_bar_size_small].objType == PPLOBJ_STR);
        // The size of the bars must be finite
        if (gotbarsize && !gsl_finite(barsize)) {
            ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                      "The value supplied to the 'set bar' command was not finite.");
            return;
        }
        if (gotsmall) sg->bar = 0.0;
        else if (gotlarge) sg->bar = 1.0;
        else if (gotbarsize) sg->bar = barsize;
        else sg->bar = 1.0;
    } else if (strcmp_unset && (strcmp(setoption, "bar") == 0)) /* unset bar */
    {
        sg->bar = c->set->graph_default.bar;
    } else if (strcmp_set && (strcmp(setoption, "binorigin") == 0)) /* set binorigin */
    {
        // An automatic bin origin, or a value
        if (command[PARSE_set_binorigin_auto].objType == PPLOBJ_STR) {
            c->set->term_current.BinOriginAuto = 1;
        } else {
            const double tempdbl = command[PARSE_set_binorigin_bin_origin].real;
            // The value must be finite
            if (!gsl_finite(tempdbl)) {
                ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                          "The value supplied to the 'set binorigin' command was not finite.");
                return;
            }
            c->set->term_current.BinOriginAuto = 0;
            c->set->term_current.BinOrigin = command[PARSE_set_binorigin_bin_origin];
        }
    } else if (strcmp_unset && (strcmp(setoption, "binorigin") == 0)) /* unset binorigin */
    {
        c->set->term_current.BinOrigin = c->set->term_default.BinOrigin;
        c->set->term_current.BinOriginAuto = c->set->term_default.BinOriginAuto;
    } else if (strcmp_set && (strcmp(setoption, "binwidth") == 0)) /* set binwidth */
    {
        // An automatic bin width, or a value
        if (command[PARSE_set_binwidth_auto].objType == PPLOBJ_STR) {
            c->set->term_current.BinWidthAuto = 1;
        } else {
            const double tempdbl = command[PARSE_set_binwidth_bin_width].real;
            // The value must be finite
            if (!gsl_finite(tempdbl)) {
                ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                          "The value supplied to the 'set binwidth' command was not finite.");
                return;
            }
            // The bin width must be positive
            if (tempdbl <= 0) {
                ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1, "Width of histogram bins must be greater than zero.");
                return;
            }
            c->set->term_current.BinWidthAuto = 0;
            c->set->term_current.BinWidth = command[PARSE_set_binwidth_bin_width];
        }
    } else if (strcmp_unset && (strcmp(setoption, "binwidth") == 0)) /* unset binwidth */
    {
        c->set->term_current.BinWidth = c->set->term_default.BinWidth;
        c->set->term_current.BinWidthAuto = c->set->term_default.BinWidthAuto;
    } else if (strcmp_set && (strcmp(setoption, "boxfrom") == 0)) /* set boxfrom */
    {
        // An automatic box origin, or a value
        if (command[PARSE_set_boxfrom_auto].objType == PPLOBJ_STR) {
            sg->BoxFromAuto = 1;
        } else {
            const double tempdbl = command[PARSE_set_boxfrom_box_from].real;
            // The value must be finite
            if (!gsl_finite(tempdbl)) {
                ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                          "The value supplied to the 'set boxfrom' command was not finite.");
                return;
            }
            sg->BoxFromAuto = 0;
            sg->BoxFrom = command[PARSE_set_boxfrom_box_from];
        }
    } else if (strcmp_unset && (strcmp(setoption, "boxfrom") == 0)) /* unset boxfrom */
    {
        sg->BoxFrom = c->set->graph_default.BoxFrom;
        sg->BoxFromAuto = c->set->graph_default.BoxFromAuto;
    } else if (strcmp_set && (strcmp(setoption, "boxwidth") == 0)) /* set boxwidth */
    {
        // An automatic box width, or a value
        if (command[PARSE_set_boxwidth_auto].objType == PPLOBJ_STR) {
            sg->BoxWidthAuto = 1;
        } else {
            const double tempdbl = command[PARSE_set_boxwidth_box_width].real;
            // The value must be finite
            if (!gsl_finite(tempdbl)) {
                ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                          "The value supplied to the 'set boxwidth' command was not finite.");
                return;
            }
            sg->BoxWidthAuto = 0;
            sg->BoxWidth = command[PARSE_set_boxwidth_box_width];
        }
    } else if (strcmp_unset && (strcmp(setoption, "boxwidth") == 0)) /* unset boxwidth */
    {
        sg->BoxWidth = c->set->graph_default.BoxWidth;
        sg->BoxWidthAuto = c->set->graph_default.BoxWidthAuto;
    } else if (strcmp_set && (strcmp(setoption, "c1format") == 0)) /* set c1format */
    {
        // Store the expression which formats the tick labels
        if (command[PARSE_set_c1format_format_string].objType == PPLOBJ_EXP) {
            // Free the old format expression
            if (sg->c1format != NULL) {
                pplExpr_free((pplExpr *) sg->c1format);
                sg->c1format = NULL;
            }
            sg->c1format = (void *) pplExpr_cpy((pplExpr *) command[PARSE_set_c1format_format_string].auxil);
            sg->c1formatset = 1;
        }
        // Return to automatically formatted tick labels
        if (command[PARSE_set_c1format_auto_format].objType == PPLOBJ_STR) {
            // Free the old format expression
            if (sg->c1format != NULL) {
                pplExpr_free((pplExpr *) sg->c1format);
                sg->c1format = NULL;
            }
            sg->c1format = NULL;
            sg->c1formatset = 0;
        }
        // Set the orientation of the tick labels
        if (command[PARSE_set_c1format_orient].objType == PPLOBJ_STR) {
            sg->c1TickLabelRotation =
                    ppl_fetchSettingByName(&c->errcontext, (char *) command[PARSE_set_c1format_orient].auxil,
                                           SW_TICLABDIR_INT, SW_TICLABDIR_STR);
            sg->c1TickLabelRotate = c->set->graph_default.c1TickLabelRotate;
        }
        // Set the angle of rotated tick labels
        if (command[PARSE_set_c1format_rotation].objType == PPLOBJ_NUM) {
            const double r = command[PARSE_set_c1format_rotation].real;
            // The angle must be finite
            if (!gsl_finite(r)) {
                ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                          "The rotation angle supplied to the 'set c1format' command was not finite.");
                return;
            }
            sg->c1TickLabelRotate =
                    r; // TickLabelRotation will already have been set by "rotate" keyword mapping to "orient"
        }
    } else if (strcmp_unset && (strcmp(setoption, "c1format") == 0)) /* unset c1format */
    {
        // Free the format expression
        if (sg->c1format != NULL) {
            pplExpr_free((pplExpr *) sg->c1format);
            sg->c1format = NULL;
        }
        sg->c1format = (void *) pplExpr_cpy((pplExpr *) c->set->graph_default.c1format);
        sg->c1formatset = c->set->graph_default.c1formatset;
        sg->c1TickLabelRotate = c->set->graph_default.c1TickLabelRotate;
        sg->c1TickLabelRotation = c->set->graph_default.c1TickLabelRotation;
    } else if (strcmp_set && (strcmp(setoption, "c1label") == 0)) /* set c1label */
    {
        // Set the text of the label
        if (command[PARSE_set_c1label_label_text].objType == PPLOBJ_STR) {
            snprintf(sg->c1label, FNAME_LENGTH, "%s", (char *) command[PARSE_set_c1label_label_text].auxil);
            sg->c1label[FNAME_LENGTH - 1] = '\0';
        }
        // Set the angle of the label
        if (command[PARSE_set_c1label_rotation].objType == PPLOBJ_NUM) {
            const double r = command[PARSE_set_c1label_rotation].real;
            // The angle must be finite
            if (!gsl_finite(r)) {
                ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                          "The rotation angle supplied to the 'set c1label' command was not finite.");
                return;
            }
            sg->c1LabelRotate = r;
        }
    } else if (strcmp_unset && (strcmp(setoption, "c1label") == 0)) /* unset c1label */
    {
        ppl_snprintfTrunc(sg->c1label, sizeof(sg->c1label), "%s", c->set->graph_default.c1label);
        sg->c1LabelRotate = c->set->graph_default.c1LabelRotate;
    } else if (strcmp_set && (strcmp(setoption, "c1tics") == 0)) /* set c1tics */
    {
        const int m = (command[PARSE_set_c1tics_minor].objType == PPLOBJ_STR);
        const int *ptab = PARSE_TABLE_set_c1tics_;
        char *cmd = m ? "mc1tics" : "c1tics";
        // Set the major ticks, or the minor ticks
        if (!m) {
            if (setTicks(c, command, ptab, cmd, &(sg->ticsC), &(sg->ticsCM), &(sg->unitC),
                         ((sg->Cminauto[0] != SW_BOOL_TRUE) || (sg->Cmaxauto[0] != SW_BOOL_TRUE)),
                         (sg->Clog[0] == SW_BOOL_TRUE)))
                return;
        } else {
            if (setTicks(c, command, ptab, cmd, &(sg->ticsCM), &(sg->ticsC), &(sg->unitC),
                         ((sg->Cminauto[0] != SW_BOOL_TRUE) || (sg->Cmaxauto[0] != SW_BOOL_TRUE)),
                         (sg->Clog[0] == SW_BOOL_TRUE)))
                return;
        }
    } else if (strcmp_unset && (strcmp(setoption, "c1tics") == 0)) /* unset c1tics */
    {
        const int m = (command[PARSE_unset_c1tics_minor].objType == PPLOBJ_STR);
        // Unless only the minor ticks are affected, restore the major ticks to their defaults, if the units are
        // compatible
        if (!m) {
            tics_rm(&sg->ticsC);
            if (ppl_unitsDimEqual(&sg->unitC, &c->set->graph_default.unitC))
                tics_cp(&sg->ticsC, &c->set->graph_default.ticsC);
        }
        tics_rm(&sg->ticsCM);
        if (ppl_unitsDimEqual(&sg->unitC, &c->set->graph_default.unitC))
            tics_cp(&sg->ticsCM, &c->set->graph_default.ticsCM);
    } else if (strcmp_set && (strcmp(setoption, "calendar") == 0)) /* set calendar */
    {
        const char *tempstr = (char *) command[PARSE_set_calendar_calendar].auxil;
        int got = (command[PARSE_set_calendar_calendar].objType == PPLOBJ_STR);
        if (got)
            c->set->term_current.CalendarIn = c->set->term_current.CalendarOut =
                    ppl_fetchSettingByName(&c->errcontext, tempstr, SW_CALENDAR_INT, SW_CALENDAR_STR);

        // The calendar used to read dates
        tempstr = (char *) command[PARSE_set_calendar_calendarin].auxil;
        got = (command[PARSE_set_calendar_calendarin].objType == PPLOBJ_STR);
        if (got)
            c->set->term_current.CalendarIn =
                    ppl_fetchSettingByName(&c->errcontext, tempstr, SW_CALENDAR_INT, SW_CALENDAR_STR);

        // The calendar used to write dates
        tempstr = (char *) command[PARSE_set_calendar_calendarout].auxil;
        got = (command[PARSE_set_calendar_calendarout].objType == PPLOBJ_STR);
        if (got)
            c->set->term_current.CalendarOut =
                    ppl_fetchSettingByName(&c->errcontext, tempstr, SW_CALENDAR_INT, SW_CALENDAR_STR);
    } else if (strcmp_unset && (strcmp(setoption, "calendar") == 0)) /* unset calendar */
    {
        c->set->term_current.CalendarIn = c->set->term_default.CalendarIn;
        c->set->term_current.CalendarOut = c->set->term_default.CalendarOut;
    } else if (strcmp_set && (strcmp(setoption, "clip") == 0)) /* set clip */
    {
        sg->clip = SW_ONOFF_ON;
    } else if (strcmp_unset && (strcmp(setoption, "clip") == 0)) /* unset clip */
    {
        sg->clip = c->set->graph_default.clip;
    } else if (strcmp_set && (strcmp(setoption, "colkey") == 0)) /* set colkey */
    {
        char *tempstr = (char *) command[PARSE_set_colkey_pos].auxil;
        const int got = (command[PARSE_set_colkey_pos].objType == PPLOBJ_STR);

        // Turn the color key on, in the position given, if any
        sg->ColKey = SW_ONOFF_ON;
        if (got) sg->ColKeyPos = ppl_fetchSettingByName(&c->errcontext, tempstr, SW_COLKEYPOS_INT, SW_COLKEYPOS_STR);
    } else if (strcmp_unset && (strcmp(setoption, "colkey") == 0)) /* unset colkey */
    {
        sg->ColKey = c->set->graph_default.ColKey;
        sg->ColKeyPos = c->set->graph_default.ColKeyPos;
    } else if (strcmp_set && (strcmp(setoption, "colmap") == 0)) /* set colmap */
    {
        // Store the expression which maps data values to colors
        if (command[PARSE_set_colmap_color].objType == PPLOBJ_EXP) {
            // Free the old color mapping expression
            if (sg->ColMapExpr != NULL) {
                pplExpr_free((pplExpr *) sg->ColMapExpr);
                sg->ColMapExpr = NULL;
            }
            sg->ColMapExpr = (void *) pplExpr_cpy((pplExpr *) command[PARSE_set_colmap_color].auxil);
        }
        // Store the expression which selects which points are shown
        if (command[PARSE_set_colmap_mask].objType == PPLOBJ_EXP) {
            // Free the old mask expression
            if (sg->MaskExpr != NULL) {
                pplExpr_free((pplExpr *) sg->MaskExpr);
                sg->MaskExpr = NULL;
            }
            sg->MaskExpr = (void *) pplExpr_cpy((pplExpr *) command[PARSE_set_colmap_mask].auxil);
        }
        // Remove the mask
        if (command[PARSE_set_colmap_nomask].objType == PPLOBJ_STR) {
            // Free the old mask expression
            if (sg->MaskExpr != NULL) {
                pplExpr_free((pplExpr *) sg->MaskExpr);
                sg->MaskExpr = NULL;
            }
            sg->MaskExpr = NULL;
        }
    } else if (strcmp_unset && (strcmp(setoption, "colmap") == 0)) /* unset colmap */
    {
        // Free the color mapping expression
        if (sg->ColMapExpr != NULL) {
            pplExpr_free((pplExpr *) sg->ColMapExpr);
            sg->ColMapExpr = NULL;
        }
        sg->ColMapExpr = (void *) pplExpr_cpy((pplExpr *) c->set->graph_default.ColMapExpr);
        // Free the mask expression
        if (sg->MaskExpr != NULL) {
            pplExpr_free((pplExpr *) sg->MaskExpr);
            sg->MaskExpr = NULL;
        }
        sg->MaskExpr = (void *) pplExpr_cpy((pplExpr *) c->set->graph_default.MaskExpr);
    } else if (strcmp_set && (strcmp(setoption, "contours") == 0)) /* set contours */
    {
        if (command[PARSE_set_contours_label].objType == PPLOBJ_STR) sg->ContoursLabel = SW_ONOFF_ON;
        if (command[PARSE_set_contours_nolabel].objType == PPLOBJ_STR) sg->ContoursLabel = SW_ONOFF_OFF;
        // Either a number of contours, or a list of contour levels
        if (command[PARSE_set_contours_contours].objType == PPLOBJ_NUM) {
            const double n = command[PARSE_set_contours_contours].real;
            // There must be at least two contours
            if (n < 2) {
                ppl_snprintfTrunc(msg, sizeof(msg), "Contour plots must have at least two contours.");
                ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1, msg);
                return;
            }
            // There is a fixed limit on the number of contours
            if (n > MAX_CONTOURS) {
                ppl_snprintfTrunc(msg, sizeof(msg), "Contour maps cannot be constucted with more than %d contours.",
                                  MAX_CONTOURS);
                ppl_error(&c->errcontext, ERR_GENERIC, -1, -1, msg);
                return;
            }
            sg->ContoursN = (int) round(n);
            sg->ContoursListLen = -1;
        } else if (command[PARSE_set_contours_contour_list].objType == PPLOBJ_NUM) {
            int pos = PARSE_set_contours_contour_list, i = 0;
            pplObj *first = NULL;
            // Check every contour level in the list
            while (command[pos].objType == PPLOBJ_NUM) {
                pos = (int) round(command[pos].real);
                if (pos <= 0) break;
                pplObj *o = &command[pos + PARSE_set_contours_contour_contour_list];
                // Contour levels must be numbers
                if (o->objType != PPLOBJ_NUM) {
                    ppl_snprintfTrunc(msg, sizeof(msg),
                                      "Contours can only be set at numeric values; supplied value is of type <%s>.",
                                      pplObjTypeNames[o->objType]);
                    ppl_error(&c->errcontext, ERR_TYPE, -1, -1, msg);
                    return;
                }
                // Contour levels must be finite
                if (!gsl_finite(o->real)) {
                    ppl_snprintfTrunc(
                            msg, sizeof(msg),
                            "Contours can only be set at finite numeric values; supplied value is not finite.");
                    ppl_error(&c->errcontext, ERR_TYPE, -1, -1, msg);
                    return;
                }
                // Contour levels must be real
                if (o->flagComplex) {
                    ppl_snprintfTrunc(msg, sizeof(msg),
                                      "Contours can only be set at real numeric values; supplied value is complex.");
                    ppl_error(&c->errcontext, ERR_TYPE, -1, -1, msg);
                    return;
                }
                if (i == 0) first = o;
                // All the contour levels must have the same units
                else if (!ppl_unitsDimEqual(first, o)) {
                    ppl_snprintfTrunc(
                            msg, sizeof(msg),
                            "Contour positions must all have the same physical units; supplied list has multiple units, including <%s> and <%s>.",
                            ppl_printUnit(c, first, NULL, NULL, 0, 1, 0), ppl_printUnit(c, o, NULL, NULL, 1, 1, 0));
                    ppl_error(&c->errcontext, ERR_UNIT, -1, -1, msg);
                    return;
                }
                i++;
            }
            // An empty list is an internal error
            if (first == NULL) {
                ppl_error(&c->errcontext, ERR_INTERNAL, -1, -1, "Empty list of contours.");
                return;
            }
            sg->ContoursUnit = *first;
            sg->ContoursListLen = i;
            pos = PARSE_set_contours_contour_list;
            i = 0;
            // Store each contour level
            while (command[pos].objType == PPLOBJ_NUM) {
                pos = (int) round(command[pos].real);
                if (pos <= 0) break;
                pplObj *o = &command[pos + PARSE_set_contours_contour_contour_list];
                sg->ContoursList[i] = o->real;
                i++;
            }
        }
    } else if (strcmp_unset && (strcmp(setoption, "contours") == 0)) /* unset contours */
    {
        sg->ContoursN = c->set->graph_default.ContoursN;
        memcpy((void *) sg->ContoursList, (void *) c->set->graph_default.ContoursList, MAX_CONTOURS * sizeof(double));
        sg->ContoursListLen = c->set->graph_default.ContoursListLen;
        sg->ContoursUnit = c->set->graph_default.ContoursUnit;
        sg->ContoursLabel = c->set->graph_default.ContoursLabel;
    } else if (strcmp_set && (strcmp(setoption, "crange") == 0)) /* set crange */
    {
        const char *cstr = (char *) command[PARSE_set_crange_c_number].auxil;
        const int C = (int) (cstr[0] - '1');
        pplObj *min = &command[PARSE_set_crange_min];
        pplObj *max = &command[PARSE_set_crange_max];
        const int mina = (command[PARSE_set_crange_minauto].objType == PPLOBJ_STR);
        const int maxa = (command[PARSE_set_crange_maxauto].objType == PPLOBJ_STR);
        if (command[PARSE_set_crange_reverse].objType == PPLOBJ_STR) sg->Creverse[C] = SW_BOOL_TRUE;
        if (command[PARSE_set_crange_noreverse].objType == PPLOBJ_STR) sg->Creverse[C] = SW_BOOL_FALSE;
        if (command[PARSE_set_crange_renormalise].objType == PPLOBJ_STR) sg->Crenorm[C] = SW_BOOL_TRUE;
        if (command[PARSE_set_crange_norenormalise].objType == PPLOBJ_STR) sg->Crenorm[C] = SW_BOOL_FALSE;
        if ((!mina) && (min->objType != PPLOBJ_NUM) && (sg->Cminauto[C] == SW_BOOL_FALSE)) min = &sg->Cmin[C];
        if ((!maxa) && (max->objType != PPLOBJ_NUM) && (sg->Cmaxauto[C] == SW_BOOL_FALSE)) max = &sg->Cmax[C];
        // The minimum must be finite
        if ((min->objType == PPLOBJ_NUM) && (!gsl_finite(min->real))) {
            ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                      "The range supplied to the 'set crange' command had non-finite limits.");
            return;
        }
        // The maximum must be finite
        if ((max->objType == PPLOBJ_NUM) && (!gsl_finite(max->real))) {
            ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                      "The range supplied to the 'set crange' command had non-finite limits.");
            return;
        }
        // The minimum and maximum must have the same units
        if ((min->objType == PPLOBJ_NUM) && (max->objType == PPLOBJ_NUM) && (!ppl_unitsDimEqual(min, max))) {
            ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                      "Attempt to set crange with dimensionally incompatible minimum and maximum.");
            return;
        }
        // Store the minimum, or make it automatic
        if (min->objType == PPLOBJ_NUM) {
            sg->Cmin[C] = *min;
            sg->Cminauto[C] = SW_BOOL_FALSE;
        }
        // Store the maximum, or make it automatic
        if (max->objType == PPLOBJ_NUM) {
            sg->Cmax[C] = *max;
            sg->Cmaxauto[C] = SW_BOOL_FALSE;
        }
        if (mina) sg->Cminauto[C] = SW_BOOL_TRUE;
        if (maxa) sg->Cmaxauto[C] = SW_BOOL_TRUE;
        // The range of the first color axis sets the units of its ticks
        if (C == 0) {
            pplObj *newunit = (sg->Cminauto[0] != SW_BOOL_TRUE) ? &sg->Cmin[0] : &sg->Cmax[0];
            // If the range is fixed and its units have changed, the ticks no longer apply
            if ((sg->Cminauto[0] != SW_BOOL_TRUE) || (sg->Cmaxauto[0] != SW_BOOL_TRUE)) {
                if (!ppl_unitsDimEqual(&sg->unitC, newunit)) { sg->unitC = *newunit; }
                tics_rm(&sg->ticsC);
                tics_rm(&sg->ticsCM);
            }
        }
    } else if (strcmp_unset && (strcmp(setoption, "crange") == 0)) /* unset crange */
    {
        const char *cstr = (char *) command[PARSE_set_crange_c_number].auxil;
        const int C = (int) (cstr[0] - '1');
        sg->Cmin[C] = c->set->graph_default.Cmin[C];
        sg->Cminauto[C] = c->set->graph_default.Cminauto[C];
        sg->Cmax[C] = c->set->graph_default.Cmax[C];
        sg->Cmaxauto[C] = c->set->graph_default.Cmaxauto[C];
        sg->Crenorm[C] = c->set->graph_default.Crenorm[C];
        sg->Creverse[C] = c->set->graph_default.Creverse[C];
        // The range of the first color axis sets the units of its ticks
        if (C == 0) {
            pplObj *newunit = (sg->Cminauto[0] != SW_BOOL_TRUE) ? &sg->Cmin[0] : &sg->Cmax[0];
            // If the range is fixed and its units have changed, the ticks no longer apply
            if ((sg->Cminauto[0] != SW_BOOL_TRUE) || (sg->Cmaxauto[0] != SW_BOOL_TRUE)) {
                if (!ppl_unitsDimEqual(&sg->unitC, newunit)) { sg->unitC = *newunit; }
                tics_rm(&sg->ticsC);
                tics_rm(&sg->ticsCM);
            }
        }
    } else if (strcmp_set && (strcmp(setoption, "display") == 0)) /* set display */
    {
        c->set->term_current.display = SW_ONOFF_ON;
    } else if (strcmp_unset && (strcmp(setoption, "display") == 0)) /* unset display */
    {
        c->set->term_current.display = c->set->term_default.display;
    } else if (strcmp_set && (strcmp(setoption, "filter") == 0)) /* set filter */
    {
        const char *tempstr = (char *) command[PARSE_set_filter_filename].auxil;
        char *tempstr2 = (char *) command[PARSE_set_filter_filter].auxil;
        char *tempstr3 = (char *) malloc(strlen(tempstr2) + 1);
        pplObj val;
        // Failure to allocate memory is reported as an error
        if (tempstr3 == NULL) {
            ppl_error(&c->errcontext, ERR_MEMORY, -1, -1, "Out of memory.");
            return;
        }
        strcpy(tempstr3, tempstr2);
        val.refCount = 1;
        pplObjStr(&val, 0, 1, tempstr3); // declare object not to be malloced, since ppl_dictRemoveKey will free it
        ppl_dictAppendCpy(c->set->filters, tempstr, &val, sizeof(pplObj));
    } else if (strcmp_unset && (strcmp(setoption, "filter") == 0)) /* unset filter */
    {
        const char *tempstr = (char *) command[PARSE_set_filter_filename].auxil;
        pplObj *tempobj = (pplObj *) ppl_dictLookup(c->set->filters, tempstr);
        // Warn about a filter which does not exist
        if (tempobj == NULL) {
            ppl_warning(&c->errcontext, ERR_GENERIC, "Attempt to unset a filter which did not exist.");
            return;
        }
        ppl_garbageObject(tempobj);
        ppl_dictRemoveKey(c->set->filters, tempstr);
    } else if (strcmp_set && (strcmp(setoption, "fontsize") == 0)) /* set fontsize */
    {
        const double tempdbl = command[PARSE_set_fontsize_fontsize].real;
        // The value must be finite
        if (!gsl_finite(tempdbl)) {
            ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                      "The value supplied to the 'set fontsize' command was not finite.");
            return;
        }
        // The font size must be positive
        if (tempdbl <= 0.0) {
            ppl_error(&c->errcontext, ERR_GENERIC, -1, -1,
                      "Font sizes are not allowed to be less than or equal to zero.");
            return;
        }
        sg->FontSize = tempdbl;
    } else if (strcmp_unset && (strcmp(setoption, "fontsize") == 0)) /* unset fontsize */
    {
        sg->FontSize = c->set->graph_default.FontSize;
    } else if ((strcmp(setoption, "axescolor") == 0) || (strcmp(setoption, "gridmajcolor") == 0) ||
               (strcmp(setoption, "gridmincolor") == 0) ||
               (strcmp(setoption, "textcolor") == 0)) /* set axescolor | set gridmajcolor | set gridmincolor */
    {
        // Unset restores the default color; set changes it
        if (strcmp_unset) {
            // The color of the axes
            if (strcmp(setoption, "axescolor") == 0) {
                sg->AxesColor = c->set->graph_default.AxesColor;
                sg->AxesCol1234Space = c->set->graph_default.AxesCol1234Space;
                sg->AxesColor1 = c->set->graph_default.AxesColor1;
                sg->AxesColor2 = c->set->graph_default.AxesColor2;
                sg->AxesColor3 = c->set->graph_default.AxesColor3;
                sg->AxesColor4 = c->set->graph_default.AxesColor4;
                sg->AxesColorAlpha = c->set->graph_default.AxesColorAlpha;
            }
            // The color of major grid lines
            if (strcmp(setoption, "gridmajcolor") == 0) {
                sg->GridMajColor = c->set->graph_default.GridMajColor;
                sg->GridMajCol1234Space = c->set->graph_default.GridMajCol1234Space;
                sg->GridMajColor1 = c->set->graph_default.GridMajColor1;
                sg->GridMajColor2 = c->set->graph_default.GridMajColor2;
                sg->GridMajColor3 = c->set->graph_default.GridMajColor3;
                sg->GridMajColor4 = c->set->graph_default.GridMajColor4;
                sg->GridMajColorAlpha = c->set->graph_default.GridMajColorAlpha;
            }
            // The color of minor grid lines
            if (strcmp(setoption, "gridmincolor") == 0) {
                sg->GridMinColor = c->set->graph_default.GridMinColor;
                sg->GridMinCol1234Space = c->set->graph_default.GridMinCol1234Space;
                sg->GridMinColor1 = c->set->graph_default.GridMinColor1;
                sg->GridMinColor2 = c->set->graph_default.GridMinColor2;
                sg->GridMinColor3 = c->set->graph_default.GridMinColor3;
                sg->GridMinColor4 = c->set->graph_default.GridMinColor4;
                sg->GridMinColorAlpha = c->set->graph_default.GridMinColorAlpha;
            }
            // The color of text
            if (strcmp(setoption, "textcolor") == 0) {
                sg->TextColor = c->set->graph_default.TextColor;
                sg->TextCol1234Space = c->set->graph_default.TextCol1234Space;
                sg->TextColor1 = c->set->graph_default.TextColor1;
                sg->TextColor2 = c->set->graph_default.TextColor2;
                sg->TextColor3 = c->set->graph_default.TextColor3;
                sg->TextColor4 = c->set->graph_default.TextColor4;
                sg->TextColorAlpha = c->set->graph_default.TextColorAlpha;
            }
        } else {
            unsigned char useCol, use1234;
            if (strcmp(setoption, "axescolor") == 0)
                ppl_colorFromObj(c, &command[PARSE_set_axescolor_color], &sg->AxesColor, &sg->AxesCol1234Space, NULL,
                                 &sg->AxesColor1, &sg->AxesColor2, &sg->AxesColor3, &sg->AxesColor4,
                                 &sg->AxesColorAlpha, &useCol, &use1234, NULL);
            if (strcmp(setoption, "gridmajcolor") == 0)
                ppl_colorFromObj(c, &command[PARSE_set_gridmajcolor_color], &sg->GridMajColor, &sg->GridMajCol1234Space,
                                 NULL, &sg->GridMajColor1, &sg->GridMajColor2, &sg->GridMajColor3, &sg->GridMajColor4,
                                 &sg->GridMajColorAlpha, &useCol, &use1234, NULL);
            if (strcmp(setoption, "gridmincolor") == 0)
                ppl_colorFromObj(c, &command[PARSE_set_gridmincolor_color], &sg->GridMinColor, &sg->GridMinCol1234Space,
                                 NULL, &sg->GridMinColor1, &sg->GridMinColor2, &sg->GridMinColor3, &sg->GridMinColor4,
                                 &sg->GridMinColorAlpha, &useCol, &use1234, NULL);
            if (strcmp(setoption, "textcolor") == 0)
                ppl_colorFromObj(c, &command[PARSE_set_textcolor_color], &sg->TextColor, &sg->TextCol1234Space, NULL,
                                 &sg->TextColor1, &sg->TextColor2, &sg->TextColor3, &sg->TextColor4,
                                 &sg->TextColorAlpha, &useCol, &use1234, NULL);
        }
    } else if (strcmp_set && (strcmp(setoption, "grid") == 0)) /* set grid */
    {
        int pos = PARSE_set_grid_0axes;
        // With no axes named, draw the grid from the default axes
        if (command[pos].objType != PPLOBJ_NUM) {
            // If the grid was off, draw it from the default axes
            if (sg->grid != SW_ONOFF_ON) {
                for (int i = 0; i < MAX_AXES; i++) sg->GridAxisX[i] = c->set->graph_default.GridAxisX[i];
                for (int i = 0; i < MAX_AXES; i++) sg->GridAxisY[i] = c->set->graph_default.GridAxisY[i];
                for (int i = 0; i < MAX_AXES; i++) sg->GridAxisZ[i] = c->set->graph_default.GridAxisZ[i];
            }
            sg->grid = SW_ONOFF_ON;
        } else {
            int i;
            // If the grid was off, clear the list of axes it is drawn from
            if (sg->grid != SW_ONOFF_ON) {
                for (i = 0; i < MAX_AXES; i++) sg->GridAxisX[i] = 0;
                for (i = 0; i < MAX_AXES; i++) sg->GridAxisY[i] = 0;
                for (i = 0; i < MAX_AXES; i++) sg->GridAxisZ[i] = 0;
            }
            sg->grid = SW_ONOFF_ON;
            // Draw the grid from each axis named
            while (command[pos].objType == PPLOBJ_NUM) {
                pos = (int) round(command[pos].real);
                if (pos <= 0) break;
                const int anum = (int) round(command[pos + PARSE_set_grid_axis_0axes].real);
                i = (int) round(command[pos + PARSE_set_grid_axis_0axes].exponent[0]);
                // Mark the axis in the requested direction
                if (i == 1) {
                    sg->GridAxisY[anum] = 1;
                } else if (i == 2) {
                    sg->GridAxisZ[anum] = 1;
                } else {
                    sg->GridAxisX[anum] = 1;
                }
            }
        }
    } else if (strcmp_unset && (strcmp(setoption, "grid") == 0)) /* unset grid */
    {
        sg->grid = c->set->graph_default.grid;
        for (int i = 0; i < MAX_AXES; i++) sg->GridAxisX[i] = c->set->graph_default.GridAxisX[i];
        for (int i = 0; i < MAX_AXES; i++) sg->GridAxisY[i] = c->set->graph_default.GridAxisY[i];
        for (int i = 0; i < MAX_AXES; i++) sg->GridAxisZ[i] = c->set->graph_default.GridAxisZ[i];
    } else if (strcmp_set && (strcmp(setoption, "key") == 0)) /* set key */
    {
        sg->key = SW_ONOFF_ON; // Turn key on
        if (command[PARSE_set_key_offset].objType == PPLOBJ_NUM) // Horizontal offset
        {
            const double tempdbl = command[PARSE_set_key_offset].real;
            // The value must be finite
            if (!gsl_finite(tempdbl)) {
                ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                          "The horizontal offset supplied to the 'set key' command was not finite.");
            } else sg->KeyXOff.real = tempdbl;
        }
        if (command[PARSE_set_key_offset + 1].objType == PPLOBJ_NUM) // Vertical offset
        {
            const double tempdbl = command[PARSE_set_key_offset + 1].real;
            // The value must be finite
            if (!gsl_finite(tempdbl)) {
                ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                          "The vertical offset supplied to the 'set key' command was not finite.");
            } else sg->KeyYOff.real = tempdbl;
        }

        // Now work out position of key
        if (command[PARSE_set_key_pos].objType == PPLOBJ_STR) {
            sg->KeyPos = ppl_fetchSettingByName(&c->errcontext, (char *) command[PARSE_set_key_pos].auxil,
                                                SW_KEYPOS_INT, SW_KEYPOS_STR);
        }
        // Move the key horizontally, keeping its vertical position
        if (command[PARSE_set_key_xpos].objType == PPLOBJ_STR) {
            const char *tempstr = command[PARSE_set_key_xpos].auxil;
            // A horizontal position was given
            if (tempstr != NULL) {
                // Move the key to the left, keeping its vertical position
                if (strcmp(tempstr, "left") == 0) {
                    if ((sg->KeyPos == SW_KEYPOS_TR) || (sg->KeyPos == SW_KEYPOS_TM) || (sg->KeyPos == SW_KEYPOS_TL))
                        sg->KeyPos = SW_KEYPOS_TL;
                    else if ((sg->KeyPos == SW_KEYPOS_BR) || (sg->KeyPos == SW_KEYPOS_BM) ||
                             (sg->KeyPos == SW_KEYPOS_BL))
                        sg->KeyPos = SW_KEYPOS_BL;
                    else sg->KeyPos = SW_KEYPOS_ML;
                }
                // Move the key to the horizontal centre, keeping its vertical position
                if (strcmp(tempstr, "xcenter") == 0) {
                    if ((sg->KeyPos == SW_KEYPOS_TR) || (sg->KeyPos == SW_KEYPOS_TM) || (sg->KeyPos == SW_KEYPOS_TL))
                        sg->KeyPos = SW_KEYPOS_TM;
                    else if ((sg->KeyPos == SW_KEYPOS_BR) || (sg->KeyPos == SW_KEYPOS_BM) ||
                             (sg->KeyPos == SW_KEYPOS_BL))
                        sg->KeyPos = SW_KEYPOS_BM;
                    else sg->KeyPos = SW_KEYPOS_MM;
                }
                // Move the key to the right, keeping its vertical position
                if (strcmp(tempstr, "right") == 0) {
                    if ((sg->KeyPos == SW_KEYPOS_TR) || (sg->KeyPos == SW_KEYPOS_TM) || (sg->KeyPos == SW_KEYPOS_TL))
                        sg->KeyPos = SW_KEYPOS_TR;
                    else if ((sg->KeyPos == SW_KEYPOS_BR) || (sg->KeyPos == SW_KEYPOS_BM) ||
                             (sg->KeyPos == SW_KEYPOS_BL))
                        sg->KeyPos = SW_KEYPOS_BR;
                    else sg->KeyPos = SW_KEYPOS_MR;
                }
            }
        }
        // Move the key vertically, keeping its horizontal position
        if (command[PARSE_set_key_ypos].objType == PPLOBJ_STR) {
            const char *tempstr = command[PARSE_set_key_ypos].auxil;
            // A vertical position was given
            if (tempstr != NULL) {
                // Move the key to the top, keeping its horizontal position
                if (strcmp(tempstr, "top") == 0) {
                    if ((sg->KeyPos == SW_KEYPOS_TL) || (sg->KeyPos == SW_KEYPOS_ML) || (sg->KeyPos == SW_KEYPOS_BL))
                        sg->KeyPos = SW_KEYPOS_TL;
                    else if ((sg->KeyPos == SW_KEYPOS_TR) || (sg->KeyPos == SW_KEYPOS_MR) ||
                             (sg->KeyPos == SW_KEYPOS_BR))
                        sg->KeyPos = SW_KEYPOS_TR;
                    else sg->KeyPos = SW_KEYPOS_TM;
                }
                // Move the key to the vertical centre, keeping its horizontal position
                if (strcmp(tempstr, "ycenter") == 0) {
                    if ((sg->KeyPos == SW_KEYPOS_TL) || (sg->KeyPos == SW_KEYPOS_ML) || (sg->KeyPos == SW_KEYPOS_BL))
                        sg->KeyPos = SW_KEYPOS_ML;
                    else if ((sg->KeyPos == SW_KEYPOS_TR) || (sg->KeyPos == SW_KEYPOS_MR) ||
                             (sg->KeyPos == SW_KEYPOS_BR))
                        sg->KeyPos = SW_KEYPOS_MR;
                    else sg->KeyPos = SW_KEYPOS_MM;
                }
                // Move the key to the bottom, keeping its horizontal position
                if (strcmp(tempstr, "bottom") == 0) {
                    if ((sg->KeyPos == SW_KEYPOS_TL) || (sg->KeyPos == SW_KEYPOS_ML) || (sg->KeyPos == SW_KEYPOS_BL))
                        sg->KeyPos = SW_KEYPOS_BL;
                    else if ((sg->KeyPos == SW_KEYPOS_TR) || (sg->KeyPos == SW_KEYPOS_MR) ||
                             (sg->KeyPos == SW_KEYPOS_BR))
                        sg->KeyPos = SW_KEYPOS_BR;
                    else sg->KeyPos = SW_KEYPOS_BM;
                }
            }
        }
    } else if (strcmp_unset && (strcmp(setoption, "key") == 0)) /* unset key */
    {
        sg->key = c->set->graph_default.key;
        sg->KeyPos = c->set->graph_default.KeyPos;
        sg->KeyXOff = c->set->graph_default.KeyXOff;
        sg->KeyYOff = c->set->graph_default.KeyYOff;
    } else if (strcmp_set && (strcmp(setoption, "keycolumns") == 0)) /* set keycolumns */
    {
        // A number of columns, or automatic
        if (command[PARSE_set_keycolumns_key_columns].objType == PPLOBJ_NUM) {
            const double tempdbl = command[PARSE_set_keycolumns_key_columns].real;
            // The value must be finite
            if (!gsl_finite(tempdbl)) {
                ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                          "The value supplied to the 'set keycolumns' command was not finite.");
                return;
            }
            // The number of columns must be positive
            if (tempdbl <= 0.0) {
                ppl_error(&c->errcontext, ERR_GENERIC, -1, -1,
                          "Number of key columns is not allowed to be less than or equal to zero.");
                return;
            }
            sg->KeyColumns = (int) round(tempdbl);
        } else {
            sg->KeyColumns = c->set->graph_default.KeyColumns; // set keycolumns auto -- equivalent to unset
        }
    } else if (strcmp_unset && (strcmp(setoption, "keycolumns") == 0)) /* unset keycolumns */
    {
        sg->KeyColumns = c->set->graph_default.KeyColumns;
    } else if (strcmp_set && (strcmp(setoption, "label") == 0)) /* set label */
    {
        if (ll != NULL) ppllabel_add(c, ll, in, pl, PARSE_TABLE_set_label_);
    } else if (strcmp_unset && (strcmp(setoption, "label") == 0)) /* unset label */
    {
        if (ll != NULL) ppllabel_unset(c, ll, in, pl, PARSE_TABLE_unset_label_);
    } else if (strcmp_set && (strcmp(setoption, "linewidth") == 0)) /* set linewidth */
    {
        const double tempdbl = command[PARSE_set_linewidth_linewidth].real;
        // The value must be finite
        if (!gsl_finite(tempdbl)) {
            ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                      "The value supplied to the 'set linewidth' command was not finite.");
            return;
        }
        // The line width must be positive
        if (tempdbl <= 0.0) {
            ppl_error(&c->errcontext, ERR_GENERIC, -1, -1,
                      "Line widths are not allowed to be less than or equal to zero.");
            return;
        }
        sg->LineWidth = tempdbl;
    } else if (strcmp_unset && (strcmp(setoption, "linewidth") == 0)) /* unset linewidth */
    {
        sg->LineWidth = c->set->graph_default.LineWidth;
    } else if ((strcmp_set && (strcmp(setoption, "logscale") == 0)) || /* set logscale */
               (strcmp_unset && (strcmp(setoption, "logscale") == 0)) || /* unset logscale */
               (strcmp_set && (strcmp(setoption, "nologscale") == 0))) {
        const int sl = (strcmp_set && (strcmp(setoption, "logscale") == 0));
        const int ul = (strcmp_unset && (strcmp(setoption, "logscale") == 0));
        const int snl = (strcmp_set && (strcmp(setoption, "nologscale") == 0));
        int b = 10;
        int pos = sl ? PARSE_set_logscale_0axes : (ul ? PARSE_unset_logscale_0axes : PARSE_set_nologscale_0axes);
        const int ap = sl ? PARSE_set_logscale_axis_0axes
                          : (ul ? PARSE_unset_logscale_axis_0axes : PARSE_set_nologscale_axis_0axes);
        const int c1p = sl ? PARSE_set_logscale_c1log_0axes
                           : (ul ? PARSE_unset_logscale_c1log_0axes : PARSE_set_nologscale_c1log_0axes);
        const int c2p = sl ? PARSE_set_logscale_c2log_0axes
                           : (ul ? PARSE_unset_logscale_c2log_0axes : PARSE_set_nologscale_c2log_0axes);
        const int c3p = sl ? PARSE_set_logscale_c3log_0axes
                           : (ul ? PARSE_unset_logscale_c3log_0axes : PARSE_set_nologscale_c3log_0axes);
        const int c4p = sl ? PARSE_set_logscale_c4log_0axes
                           : (ul ? PARSE_unset_logscale_c4log_0axes : PARSE_set_nologscale_c4log_0axes);
        const int tp = sl ? PARSE_set_logscale_tlog_0axes
                          : (ul ? PARSE_unset_logscale_tlog_0axes : PARSE_set_nologscale_tlog_0axes);
        const int up = sl ? PARSE_set_logscale_ulog_0axes
                          : (ul ? PARSE_unset_logscale_ulog_0axes : PARSE_set_nologscale_ulog_0axes);
        const int vp = sl ? PARSE_set_logscale_vlog_0axes
                          : (ul ? PARSE_unset_logscale_vlog_0axes : PARSE_set_nologscale_vlog_0axes);
        const int setAll = (command[pos].objType != PPLOBJ_NUM);

        // Read the base of the logarithms, if given
        if (sl && (command[PARSE_set_logscale_base].objType == PPLOBJ_NUM)) {
            b = (int) round(command[PARSE_set_logscale_base].real);
            // The base must be between 2 and 1024
            if ((b < 2) || (b > 1024)) {
                ppl_snprintfTrunc(
                        msg, sizeof(msg),
                        "Attempt to use log axis with base %d. Pyxplot only supports bases in the range 2 - 1024. Defaulting to base 10.",
                        b);
                ppl_warning(&c->errcontext, ERR_GENERIC, msg);
                b = 10;
            }
        }

        // Change the axes named, or all axes
        if (!setAll) {
            // Change each axis named
            while (command[pos].objType == PPLOBJ_NUM) {
                pos = (int) round(command[pos].real);
                if (pos <= 0) break;
                // A numbered axis, or one of the c, t, u and v axes
                if (command[pos + ap].objType == PPLOBJ_NUM) {
                    const int i = (int) round(command[pos + ap].real);
                    const int j = (int) round(command[pos + ap].exponent[0]);
                    int newstate;
                    pplset_axis *a, *ad;
                    // Point to the axis, and to its default settings
                    if (j == 1) {
                        a = &ya[i];
                        ad = &c->set->YAxesDefault[i];
                    } else if (j == 2) {
                        a = &za[i];
                        ad = &c->set->ZAxesDefault[i];
                    } else {
                        a = &xa[i];
                        ad = &c->set->XAxesDefault[i];
                    }
                    int *alog = getAxisLog(c, a, 0, xa, ya, za);
                    int *adlog = getAxisLog(c, ad, 1, xa, ya, za);
                    // Setting an axis to be logarithmic enables it
                    if (sl) {
                        a->enabled = 1;
                        newstate = SW_BOOL_TRUE;
                    } else if (snl) {
                        a->enabled = 1;
                        newstate = SW_BOOL_FALSE;
                    } else {
                        newstate = *adlog;
                    }

                    // If the axis changes between linear and logarithmic, its ticks no longer apply
                    if (*alog != newstate) {
                        tics_rm(&a->tics);
                        tics_rm(&a->ticsM);
                    }
                    *alog = newstate;
                    a->tics.logBase = b;
                    a->ticsM.logBase = b;
                } else {
                    // The first color axis
                    if (command[pos + c1p].objType == PPLOBJ_STR) {
                        const int newstate = sl ? SW_BOOL_TRUE : (ul ? c->set->graph_default.Clog[0] : SW_BOOL_FALSE);
                        // If the axis changes between linear and logarithmic, its ticks no longer apply
                        if (sg->Clog[0] != newstate) {
                            tics_rm(&sg->ticsC);
                            tics_rm(&sg->ticsCM);
                        }
                        sg->Clog[0] = newstate;
                        sg->ticsC.logBase = b;
                        sg->ticsCM.logBase = b;
                    }
                    if (command[pos + c2p].objType == PPLOBJ_STR) {
                        sg->Clog[1] = sl ? SW_BOOL_TRUE : (ul ? c->set->graph_default.Clog[1] : SW_BOOL_FALSE);
                    }
                    if (command[pos + c3p].objType == PPLOBJ_STR) {
                        sg->Clog[2] = sl ? SW_BOOL_TRUE : (ul ? c->set->graph_default.Clog[2] : SW_BOOL_FALSE);
                    }
                    if (command[pos + c4p].objType == PPLOBJ_STR) {
                        sg->Clog[3] = sl ? SW_BOOL_TRUE : (ul ? c->set->graph_default.Clog[3] : SW_BOOL_FALSE);
                    }
                    if (command[pos + tp].objType == PPLOBJ_STR) {
                        sg->Tlog = sl ? SW_BOOL_TRUE : (ul ? c->set->graph_default.Tlog : SW_BOOL_FALSE);
                    }
                    if (command[pos + up].objType == PPLOBJ_STR) {
                        sg->Ulog = sl ? SW_BOOL_TRUE : (ul ? c->set->graph_default.Ulog : SW_BOOL_FALSE);
                    }
                    if (command[pos + vp].objType == PPLOBJ_STR) {
                        sg->Vlog = sl ? SW_BOOL_TRUE : (ul ? c->set->graph_default.Vlog : SW_BOOL_FALSE);
                    }
                }
            }
        } else if (!ul) // set logscale or nologscale on all axes
        {
            int *alog;
            pplset_axis *a;
            const int newstate = sl ? SW_BOOL_TRUE : SW_BOOL_FALSE;
            // If the color axis changes between linear and logarithmic, its ticks no longer apply
            if (sg->Clog[0] != newstate) {
                tics_rm(&sg->ticsC);
                tics_rm(&sg->ticsCM);
            }
            sg->Clog[0] = sg->Clog[1] = sg->Clog[2] = sg->Clog[3] = sg->Tlog = sg->Ulog = sg->Vlog = newstate;
            // Change all enabled x axes
            for (int i = 0; i < MAX_AXES; i++) {
                a = &xa[i];
                // Only change axes which are enabled
                if (a->enabled) {
                    alog = getAxisLog(c, a, 0, xa, ya, za);
                    // If the axis changes between linear and logarithmic, its ticks no longer apply
                    if (*alog != newstate) {
                        tics_rm(&a->tics);
                        tics_rm(&a->ticsM);
                    }
                    *alog = newstate;
                    a->tics.logBase = a->ticsM.logBase = b;
                }
            }
            // Change all enabled y axes
            for (int i = 0; i < MAX_AXES; i++) {
                a = &ya[i];
                // Only change axes which are enabled
                if (a->enabled) {
                    alog = getAxisLog(c, a, 0, xa, ya, za);
                    // If the axis changes between linear and logarithmic, its ticks no longer apply
                    if (*alog != newstate) {
                        tics_rm(&a->tics);
                        tics_rm(&a->ticsM);
                    }
                    *alog = newstate;
                    a->tics.logBase = a->ticsM.logBase = b;
                }
            }
            // Change all enabled z axes
            for (int i = 0; i < MAX_AXES; i++) {
                a = &za[i];
                // Only change axes which are enabled
                if (a->enabled) {
                    alog = getAxisLog(c, a, 0, xa, ya, za);
                    // If the axis changes between linear and logarithmic, its ticks no longer apply
                    if (*alog != newstate) {
                        tics_rm(&a->tics);
                        tics_rm(&a->ticsM);
                    }
                    *alog = newstate;
                    a->tics.logBase = a->ticsM.logBase = b;
                }
            }
        } else // unset logscale on all axes
        {
            int *alog, *adlog;
            pplset_axis *a, *ad;
            // If the color axis changes between linear and logarithmic, its ticks no longer apply
            if (sg->Clog[0] != c->set->graph_default.Clog[0]) {
                tics_rm(&sg->ticsC);
                tics_rm(&sg->ticsCM);
            }
            sg->Clog[0] = c->set->graph_default.Clog[0];
            sg->Clog[1] = c->set->graph_default.Clog[1];
            sg->Clog[2] = c->set->graph_default.Clog[2];
            sg->Clog[3] = c->set->graph_default.Clog[3];
            sg->Tlog = c->set->graph_default.Tlog;
            sg->Ulog = c->set->graph_default.Ulog;
            sg->Vlog = c->set->graph_default.Vlog;
            // Restore the default for all enabled x axes
            for (int i = 0; i < MAX_AXES; i++) {
                a = &xa[i];
                ad = &c->set->XAxesDefault[i];
                // Only change axes which are enabled
                if (a->enabled) {
                    alog = getAxisLog(c, a, 0, xa, ya, za);
                    adlog = getAxisLog(c, ad, 1, xa, ya, za);
                    // If the axis changes between linear and logarithmic, its ticks no longer apply
                    if (*alog != *adlog) {
                        tics_rm(&a->tics);
                        tics_rm(&a->ticsM);
                    }
                    *alog = *adlog;
                    a->tics.logBase = a->ticsM.logBase = b;
                }
            }
            // Restore the default for all enabled y axes
            for (int i = 0; i < MAX_AXES; i++) {
                a = &ya[i];
                ad = &c->set->YAxesDefault[i];
                // Only change axes which are enabled
                if (a->enabled) {
                    alog = getAxisLog(c, a, 0, xa, ya, za);
                    adlog = getAxisLog(c, ad, 1, xa, ya, za);
                    // If the axis changes between linear and logarithmic, its ticks no longer apply
                    if (*alog != *adlog) {
                        tics_rm(&a->tics);
                        tics_rm(&a->ticsM);
                    }
                    *alog = *adlog;
                    a->tics.logBase = a->ticsM.logBase = b;
                }
            }
            // Restore the default for all enabled z axes
            for (int i = 0; i < MAX_AXES; i++) {
                a = &za[i];
                ad = &c->set->ZAxesDefault[i];
                // Only change axes which are enabled
                if (a->enabled) {
                    alog = getAxisLog(c, a, 0, xa, ya, za);
                    adlog = getAxisLog(c, ad, 1, xa, ya, za);
                    // If the axis changes between linear and logarithmic, its ticks no longer apply
                    if (*alog != *adlog) {
                        tics_rm(&a->tics);
                        tics_rm(&a->ticsM);
                    }
                    *alog = *adlog;
                    a->tics.logBase = a->ticsM.logBase = b;
                }
            }
        }
    } else if (strcmp_set && (strcmp(setoption, "multiplot") == 0)) /* set multiplot */
    {
        c->set->term_current.multiplot = SW_ONOFF_ON;
    } else if (strcmp_unset && (strcmp(setoption, "multiplot") == 0)) /* unset multiplot */
    {
        if ((c->set->term_default.multiplot == SW_ONOFF_OFF) && (c->set->term_current.multiplot == SW_ONOFF_ON))
            ppl_directive_clear(c, pl, in, interactive);
        c->set->term_current.multiplot = c->set->term_default.multiplot;
    } else if (strcmp_set && (strcmp(setoption, "noarrow") == 0)) /* set noarrow */
    {
        if (al != NULL) pplarrow_remove(c, al, in, pl, PARSE_TABLE_set_noarrow_, 0);
    } else if (strcmp_set && (strcmp(setoption, "nobackup") == 0)) /* set nobackup */
    {
        c->set->term_current.backup = SW_ONOFF_OFF;
    } else if (strcmp_set && (strcmp(setoption, "noc1format") == 0)) /* set noc1format */
    {
        sg->c1format = NULL;
        sg->c1formatset = 0;
    } else if (strcmp_set && (strcmp(setoption, "noc1label") == 0)) /* set noc1label */
    {
        sg->c1label[0] = '\0';
    } else if (strcmp_set && (strcmp(setoption, "noc1tics") == 0)) /* set noc1tics */
    {
        const int m = (command[PARSE_set_notics_minor].objType == PPLOBJ_STR);
        if (!m) { setNoTicks(&(sg->ticsC)); }
        setNoTicks(&(sg->ticsCM));
    } else if (strcmp_set && (strcmp(setoption, "noclip") == 0)) /* set noclip */
    {
        sg->clip = SW_ONOFF_OFF;
    } else if (strcmp_set && (strcmp(setoption, "nocolkey") == 0)) /* set nocolkey */
    {
        sg->ColKey = SW_ONOFF_OFF;
    } else if (strcmp_set && (strcmp(setoption, "nodisplay") == 0)) /* set nodisplay */
    {
        c->set->term_current.display = SW_ONOFF_OFF;
    } else if (strcmp_set && (strcmp(setoption, "nogrid") == 0)) /* set nogrid */
    {
        int pos = PARSE_set_nogrid_0axes;
        // With no axes named, turn the grid off
        if (command[pos].objType != PPLOBJ_NUM) {
            sg->grid = SW_ONOFF_OFF;
        } else {
            // Stop drawing the grid from each axis named
            while (command[pos].objType == PPLOBJ_NUM) {
                pos = (int) round(command[pos].real);
                if (pos <= 0) break;
                const int anum = (int) round(command[pos + PARSE_set_nogrid_axis_0axes].real);
                const int i = (int) round(command[pos + PARSE_set_nogrid_axis_0axes].exponent[0]);
                // Unmark the axis in the requested direction
                if (i == 1) {
                    sg->GridAxisY[anum] = 0;
                } else if (i == 2) {
                    sg->GridAxisZ[anum] = 0;
                } else {
                    sg->GridAxisX[anum] = 0;
                }
            }
        }
    } else if (strcmp_set && (strcmp(setoption, "nokey") == 0)) /* set nokey */
    {
        sg->key = SW_ONOFF_OFF;
    } else if (strcmp_set && (strcmp(setoption, "nolabel") == 0)) /* set nolabel */
    {
        if (ll != NULL) ppllabel_remove(c, ll, in, pl, PARSE_TABLE_set_nolabel_, 0);
    } else if (strcmp_set && (strcmp(setoption, "nomultiplot") == 0)) /* set nomultiplot */
    {
        if (c->set->term_current.multiplot != SW_ONOFF_OFF) ppl_directive_clear(c, pl, in, interactive);
        c->set->term_current.multiplot = SW_ONOFF_OFF;
    } else if (strcmp_set && (strcmp(setoption, "notics") == 0)) /* set notics */
    {
        const int m = (command[PARSE_set_notics_minor].objType == PPLOBJ_STR);
        // Remove the ticks from the axis named, or from all axes
        if (command[PARSE_set_notics_axis].objType == PPLOBJ_NUM) {
            const int i = (int) round(command[PARSE_set_notics_axis].real);
            const int j = (int) round(command[PARSE_set_notics_axis].exponent[0]);
            // Axis settings cannot be changed for multiplot items which have no axes
            if (!((xa == NULL) || (ya == NULL) || (za == NULL))) {
                // Point to the axis in the requested direction; unless only the minor ticks are affected, remove the
                // major ticks too
                if (j == 1) {
                    pplset_axis *a = &ya[i];
                    if (!m) { setNoTicks(&(a->tics)); }
                    setNoTicks(&(a->ticsM));
                } else if (j == 2) {
                    pplset_axis *a = &za[i];
                    if (!m) { setNoTicks(&(a->tics)); }
                    setNoTicks(&(a->ticsM));
                } else {
                    pplset_axis *a = &xa[i];
                    if (!m) { setNoTicks(&(a->tics)); }
                    setNoTicks(&(a->ticsM));
                }
            }
        } else if (!((xa == NULL) || (ya == NULL) || (za == NULL))) {
            // Axis settings cannot be changed for multiplot items which have no axes
            // Remove the ticks from all enabled x axes
            for (int i = 0; i < MAX_AXES; i++) {
                pplset_axis *a = &xa[i];
                // Only change axes which are enabled
                if (a->enabled) {
                    if (!m) { setNoTicks(&(a->tics)); }
                    setNoTicks(&(a->ticsM));
                }
            }
            // Remove the ticks from all enabled y axes
            for (int i = 0; i < MAX_AXES; i++) {
                pplset_axis *a = &ya[i];
                // Only change axes which are enabled
                if (a->enabled) {
                    if (!m) { setNoTicks(&(a->tics)); }
                    setNoTicks(&(a->ticsM));
                }
            }
            // Remove the ticks from all enabled z axes
            for (int i = 0; i < MAX_AXES; i++) {
                pplset_axis *a = &za[i];
                // Only change axes which are enabled
                if (a->enabled) {
                    if (!m) { setNoTicks(&(a->tics)); }
                    setNoTicks(&(a->ticsM));
                }
            }
        }
    } else if (strcmp_set && (strcmp(setoption, "notitle") == 0)) /* set notitle */
    {
        strcpy(sg->title, "");
    } else if (strcmp_set && (strcmp(setoption, "noxformat") == 0)) /* set noxformat */
    {
        const int i = (int) round(command[PARSE_set_noxformat_axis].real);
        const int j = (int) round(command[PARSE_set_noxformat_axis].exponent[0]);
        // Axis settings cannot be changed for multiplot items which have no axes
        if (!((xa == NULL) || (ya == NULL) || (za == NULL))) {
            pplset_axis *a, *ad;
            // Point to the axis, and to its default settings
            if (j == 1) {
                a = &ya[i];
                ad = &c->set->YAxesDefault[i];
            } else if (j == 2) {
                a = &za[i];
                ad = &c->set->ZAxesDefault[i];
            } else {
                a = &xa[i];
                ad = &c->set->XAxesDefault[i];
            }

            // Return to automatically formatted tick labels, at the default angle
            a->enabled = 1;
            // Free the old format expression
            if (a->format != NULL) {
                pplExpr_free((pplExpr *) a->format);
                a->format = NULL;
            }
            a->TickLabelRotation = ad->TickLabelRotation;
            a->TickLabelRotate = ad->TickLabelRotate;
        }
    } else if (strcmp_set && (strcmp(setoption, "noxlabel") == 0)) /* set noxlabel */
    {
        const int i = (int) round(command[PARSE_set_noxlabel_axis].real);
        const int j = (int) round(command[PARSE_set_noxlabel_axis].exponent[0]);
        // Axis settings cannot be changed for multiplot items which have no axes
        if (!((xa == NULL) || (ya == NULL) || (za == NULL))) {
            pplset_axis *a;
            if (j == 1) a = &ya[i];
            else if (j == 2) a = &za[i];
            else a = &xa[i];
            a->enabled = 1;
            // Free the old label
            free(a->label);
            a->label = NULL;
            a->label = NULL;
        }
    } else if (strcmp_set && (strcmp(setoption, "numerics") == 0)) /* set numerics */
    {
        const char *tempstr = (char *) command[PARSE_set_numerics_complex].auxil;
        int got = (command[PARSE_set_numerics_complex].objType == PPLOBJ_STR);
        if (got)
            c->set->term_current.ComplexNumbers =
                    ppl_fetchSettingByName(&c->errcontext, tempstr, SW_ONOFF_INT, SW_ONOFF_STR);

        // How errors in numerical calculations are reported
        tempstr = (char *) command[PARSE_set_numerics_errortype].auxil;
        got = (command[PARSE_set_numerics_errortype].objType == PPLOBJ_STR);
        if (got)
            c->set->term_current.ExplicitErrors =
                    ppl_fetchSettingByName(&c->errcontext, tempstr, SW_ONOFF_INT, SW_ONOFF_STR);

        // The number of significant figures to display
        got = (command[PARSE_set_numerics_number_significant_figures].objType == PPLOBJ_NUM);
        // Check the number is sensible
        if (got) {
            const int tempint = (int) round(command[PARSE_set_numerics_number_significant_figures].real);
            // There must be at least one significant figure
            if (tempint < 1) {
                ppl_error(&c->errcontext, ERR_GENERIC, -1, -1,
                          "Numbers cannot be displayed to fewer than one significant figure.");
                return;
            }
            // There may be no more than 30 significant figures
            if (tempint > 30) {
                ppl_error(
                        &c->errcontext, ERR_GENERIC, -1, -1,
                        "It is not sensible to try to display numbers to more than 30 significant figures. Calculations in Pyxplot are only accurate to double precision.");
                return;
            }
            c->set->term_current.SignificantFigures = tempint;
        }

        // How numbers are displayed: natural, LaTeX or typeable
        tempstr = (char *) command[PARSE_set_numerics_display].auxil;
        got = (command[PARSE_set_numerics_display].objType == PPLOBJ_STR);
        if (got)
            c->set->term_current.NumDisplay =
                    ppl_fetchSettingByName(&c->errcontext, tempstr, SW_DISPLAY_INT, SW_DISPLAY_STR);
    } else if (strcmp_unset && (strcmp(setoption, "numerics") == 0)) /* unset numerics */
    {
        c->set->term_current.ComplexNumbers = c->set->term_default.ComplexNumbers;
        c->set->term_current.ExplicitErrors = c->set->term_default.ExplicitErrors;
        c->set->term_current.NumDisplay = c->set->term_default.NumDisplay;
        c->set->term_current.SignificantFigures = c->set->term_default.SignificantFigures;
    } else if (strcmp_unset && (strcmp(setoption, "numerics_sigfig") == 0)) /* unset numerics sigfig */
    {
        c->set->term_current.SignificantFigures = c->set->term_default.SignificantFigures;
    } else if (strcmp_unset && (strcmp(setoption, "numerics_errors") == 0)) /* unset numerics errors */
    {
        c->set->term_current.ExplicitErrors = c->set->term_default.ExplicitErrors;
    } else if (strcmp_unset && (strcmp(setoption, "numerics_complex") == 0)) /* unset numerics complex */
    {
        c->set->term_current.ComplexNumbers = c->set->term_default.ComplexNumbers;
    } else if (strcmp_unset && (strcmp(setoption, "numerics_display") == 0)) /* unset numerics display */
    {
        c->set->term_current.NumDisplay = c->set->term_default.NumDisplay;
    } else if (strcmp_set && (strcmp(setoption, "origin") == 0)) /* set origin */
    {
        const double x = command[PARSE_set_origin_origin].real;
        const double y = command[PARSE_set_origin_origin + 1].real;
        sg->OriginX.real = x;
        sg->OriginY.real = y;
    } else if (strcmp_unset && (strcmp(setoption, "origin") == 0)) /* unset origin */
    {
        sg->OriginX = c->set->graph_default.OriginX;
        sg->OriginY = c->set->graph_default.OriginY;
    } else if (strcmp_set && (strcmp(setoption, "output") == 0)) /* set output */
    {
        const char *tempstr = (char *) command[PARSE_set_output_filename].auxil;
        strncpy(c->set->term_current.output, tempstr, FNAME_LENGTH - 1);
        c->set->term_current.output[FNAME_LENGTH - 1] = '\0';
    } else if (strcmp_unset && (strcmp(setoption, "output") == 0)) /* unset output */
    {
        ppl_snprintfTrunc(c->set->term_current.output, FNAME_LENGTH, "%s", c->set->term_default.output);
    } else if (strcmp_set && (strcmp(setoption, "palette") == 0)) /* set palette */
    {
        // The palette is either a list of colors written in the command, or a list object
        if (command[PARSE_set_palette_palette].objType == PPLOBJ_NUM) {
            int pos = PARSE_set_palette_palette, count = 0;
            // Store each color in the list
            while (command[pos].objType == PPLOBJ_NUM) {
                unsigned char d1, d2;
                pos = (int) round(command[pos].real);
                if (pos <= 0) break;
                // There is a fixed limit on the length of the palette
                if (count >= PALETTE_LENGTH - 1) {
                    ppl_warning(
                            &c->errcontext, ERR_GENERIC,
                            "The 'set palette' command has been passed a palette which is too long; truncating it.");
                    break;
                }
                const pplObj *co = &command[pos + PARSE_set_palette_color_palette];
                c->set->palette_current[count] = -1;
                ppl_colorFromObj(c, co, &c->set->palette_current[count], &c->set->paletteS_current[count], NULL,
                                 &c->set->palette1_current[count], &c->set->palette2_current[count],
                                 &c->set->palette3_current[count], &c->set->palette4_current[count],
                                 &c->set->paletteA_current[count], &d1, &d2, NULL);
                count++;
            }
            c->set->palette_current[count] = -1;
        } else {
            const pplObj *lo = &command[PARSE_set_palette_list];
            list *l = (list *) lo->auxil;
            int i;
            // The expression must evaluate to a list
            if (lo->objType != PPLOBJ_LIST) {
                ppl_snprintfTrunc(
                        msg, sizeof(msg),
                        "The 'set palette' command can only generate palettes from objects of type list; supplied object has type <%s>.",
                        pplObjTypeNames[lo->objType]);
                ppl_error(&c->errcontext, ERR_TYPE, -1, -1, msg);
                return;
            }
            const int ll = ppl_listLen(l);
            // The list must not be empty
            if (ll < 1) {
                ppl_snprintfTrunc(msg, sizeof(msg), "The 'set palette' command was passed a palette of zero length.");
                ppl_error(&c->errcontext, ERR_TYPE, -1, -1, msg);
                return;
            }
            // Every item in the list must be a color, or a number indexing the default colors
            for (i = 0; i < ll; i++) {
                const pplObj *o = ppl_listGetItem(l, i);
                // Report an item which is not a color
                if ((o->objType != PPLOBJ_NUM) && (o->objType != PPLOBJ_COL)) {
                    ppl_snprintfTrunc(
                            msg, sizeof(msg),
                            "Object of type <%s> in list supplied to the 'set palette' command could not be converted to a color.",
                            pplObjTypeNames[o->objType]);
                    ppl_error(&c->errcontext, ERR_TYPE, -1, -1, msg);
                    return;
                }
            }
            // Store each color in the list
            for (i = 0; i < ll; i++) {
                unsigned char d1, d2;
                const pplObj *o = ppl_listGetItem(l, i);
                // There is a fixed limit on the length of the palette
                if (i >= PALETTE_LENGTH - 1) {
                    ppl_warning(
                            &c->errcontext, ERR_GENERIC,
                            "The 'set palette' command has been passed a palette which is too long; truncating it.");
                    break;
                }
                c->set->palette_current[i] = -1;
                ppl_colorFromObj(c, o, &c->set->palette_current[i], &c->set->paletteS_current[i], NULL,
                                 &c->set->palette1_current[i], &c->set->palette2_current[i],
                                 &c->set->palette3_current[i], &c->set->palette4_current[i],
                                 &c->set->paletteA_current[i], &d1, &d2, NULL);
            }
            c->set->palette_current[i] = -1;
        }
    } else if (strcmp_unset && (strcmp(setoption, "palette") == 0)) /* unset palette */
    {
        for (i = 0; i < PALETTE_LENGTH; i++) c->set->palette_current[i] = c->set->palette_default[i];
        for (i = 0; i < PALETTE_LENGTH; i++) c->set->paletteS_current[i] = c->set->paletteS_default[i];
        for (i = 0; i < PALETTE_LENGTH; i++) c->set->palette1_current[i] = c->set->palette1_default[i];
        for (i = 0; i < PALETTE_LENGTH; i++) c->set->palette2_current[i] = c->set->palette2_default[i];
        for (i = 0; i < PALETTE_LENGTH; i++) c->set->palette3_current[i] = c->set->palette3_default[i];
        for (i = 0; i < PALETTE_LENGTH; i++) c->set->palette4_current[i] = c->set->palette4_default[i];
        for (i = 0; i < PALETTE_LENGTH; i++) c->set->paletteA_current[i] = c->set->paletteA_default[i];
    } else if (strcmp_set && (strcmp(setoption, "papersize") == 0)) /* set papersize */
    {
        // A named paper size, or a width and height
        if (command[PARSE_set_papersize_paper_name].objType == PPLOBJ_STR) {
            double d1, d2;
            const char *paperName = (char *) command[PARSE_set_papersize_paper_name].auxil;
            ppl_PaperSizeByName(paperName, &d1, &d2);
            // Look up the named paper size, whose dimensions are in millimetres, and store them in metres
            if (d1 > 0) {
                c->set->term_current.PaperHeight.real = d1 / 1000;
                c->set->term_current.PaperWidth.real = d2 / 1000;
                ppl_GetPaperName(c->set->term_current.PaperName, &d1, &d2);
            } else {
                ppl_snprintfTrunc(msg, sizeof(msg), "Unrecognised paper size '%s'.", paperName);
                ppl_error(&c->errcontext, ERR_GENERIC, -1, -1, msg);
                return;
            }
        } else {
            double d1 = command[PARSE_set_papersize_size].real;
            double d2 = command[PARSE_set_papersize_size + 1].real;
            // The width and height must be finite
            if ((!gsl_finite(d1)) || (!gsl_finite(d2))) {
                ppl_snprintfTrunc(msg, sizeof(msg),
                                  "The size coordinates supplied to the 'set papersize' command was not finite.");
                ppl_error(&c->errcontext, ERR_GENERIC, -1, -1, msg);
                return;
            }
            c->set->term_current.PaperWidth.real = d1;
            c->set->term_current.PaperHeight.real = d2;
            d1 *= 1000; // Function below takes size input in mm
            d2 *= 1000;
            ppl_GetPaperName(c->set->term_current.PaperName, &d1, &d2);
        }
    } else if (strcmp_unset && (strcmp(setoption, "papersize") == 0)) /* unset papersize */
    {
        c->set->term_current.PaperHeight.real = c->set->term_default.PaperHeight.real;
        c->set->term_current.PaperWidth.real = c->set->term_default.PaperWidth.real;
        ppl_snprintfTrunc(c->set->term_current.PaperName, sizeof(c->set->term_current.PaperName), "%s",
                          c->set->term_default.PaperName);
    } else if (strcmp_set && (strcmp(setoption, "pointlinewidth") == 0)) /* set pointlinewidth */
    {
        const double tempdbl = command[PARSE_set_pointlinewidth_pointlinewidth].real;
        // The value must be finite
        if (!gsl_finite(tempdbl)) {
            ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                      "The value supplied to the 'set pointlinewidth' command was not finite.");
            return;
        }
        // The value must be positive
        if (tempdbl <= 0.0) {
            ppl_error(&c->errcontext, ERR_GENERIC, -1, -1,
                      "Line widths are not allowed to be less than or equal to zero.");
            return;
        }
        sg->PointLineWidth = tempdbl;
    } else if (strcmp_unset && (strcmp(setoption, "pointlinewidth") == 0)) /* unset pointlinewidth */
    {
        sg->PointLineWidth = c->set->graph_default.PointLineWidth;
    } else if (strcmp_set && (strcmp(setoption, "pointsize") == 0)) /* set pointsize */
    {
        const double tempdbl = command[PARSE_set_pointsize_pointsize].real;
        // The value must be finite
        if (!gsl_finite(tempdbl)) {
            ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                      "The value supplied to the 'set pointsize' command was not finite.");
            return;
        }
        // The value must be positive
        if (tempdbl <= 0.0) {
            ppl_error(&c->errcontext, ERR_GENERIC, -1, -1,
                      "Point sizes are not allowed to be less than or equal to zero.");
            return;
        }
        sg->PointSize = tempdbl;
    } else if (strcmp_unset && (strcmp(setoption, "pointsize") == 0)) /* unset pointsize */
    {
        sg->PointSize = c->set->graph_default.PointSize;
    } else if (strcmp_set && (strcmp(setoption, "preamble") == 0)) /* set preamble */
    {
        const char *tempstr = (char *) command[PARSE_set_preamble_preamble].auxil;
        strncpy(c->set->term_current.LatexPreamble, tempstr, FNAME_LENGTH - 1);
        c->set->term_current.LatexPreamble[FNAME_LENGTH - 1] = '\0';
    } else if (strcmp_unset && (strcmp(setoption, "preamble") == 0)) /* unset preamble */
    {
        ppl_snprintfTrunc(c->set->term_current.LatexPreamble, FNAME_LENGTH, "%s", c->set->term_default.LatexPreamble);
    } else if (strcmp_set && (strcmp(setoption, "samples") == 0)) /* set samples */
    {
        // The number of samples along functions
        if (command[PARSE_set_samples_samples].objType == PPLOBJ_NUM) {
            int i = (int) round(command[PARSE_set_samples_samples].real);
            // There must be at least two samples
            if (i < 2) {
                ppl_error(&c->errcontext, ERR_GENERIC, -1, -1,
                          "Graphs cannot be constucted based on fewer than two samples.");
                i = 2;
            }
            sg->samples = i;
        }
        // The number of samples in the x direction, for functions of two variables
        if (command[PARSE_set_samples_samplesX].objType == PPLOBJ_NUM) {
            int i = (int) round(command[PARSE_set_samples_samplesX].real);
            // There must be at least two samples
            if (i < 2) {
                ppl_error(&c->errcontext, ERR_GENERIC, -1, -1,
                          "Graphs cannot be constucted based on fewer than two samples.");
                i = 2;
            }
            sg->SamplesX = i;
            sg->SamplesXAuto = SW_BOOL_FALSE;
        }
        // The number of samples in the y direction, for functions of two variables
        if (command[PARSE_set_samples_samplesY].objType == PPLOBJ_NUM) {
            int i = (int) round(command[PARSE_set_samples_samplesY].real);
            // There must be at least two samples
            if (i < 2) {
                ppl_error(&c->errcontext, ERR_GENERIC, -1, -1,
                          "Graphs cannot be constucted based on fewer than two samples.");
                i = 2;
            }
            sg->SamplesY = i;
            sg->SamplesYAuto = SW_BOOL_FALSE;
        }
        if (command[PARSE_set_samples_samplesXauto].objType == PPLOBJ_STR) sg->SamplesXAuto = SW_BOOL_TRUE;
        if (command[PARSE_set_samples_samplesYauto].objType == PPLOBJ_STR) sg->SamplesYAuto = SW_BOOL_TRUE;
        // The method used to interpolate two-dimensional data onto a grid
        if (command[PARSE_set_samples_method].objType == PPLOBJ_STR) {
            sg->Sample2DMethod =
                    ppl_fetchSettingByName(&c->errcontext, (char *) command[PARSE_set_samples_method].auxil,
                                           SW_SAMPLEMETHOD_INT, SW_SAMPLEMETHOD_STR);
        }
    } else if (strcmp_unset && (strcmp(setoption, "samples") == 0)) /* unset samples */
    {
        sg->samples = c->set->graph_default.samples;
        sg->SamplesX = c->set->graph_default.SamplesX;
        sg->SamplesXAuto = c->set->graph_default.SamplesXAuto;
        sg->SamplesY = c->set->graph_default.SamplesY;
        sg->SamplesYAuto = c->set->graph_default.SamplesYAuto;
        sg->Sample2DMethod = c->set->graph_default.Sample2DMethod;
    } else if (strcmp_set && (strcmp(setoption, "seed") == 0)) /* set seed */
    {
        long li;
        const double d = command[PARSE_set_seed_seed].real;
        // The value must be finite
        if (!gsl_finite(d)) {
            ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                      "The value supplied to the 'set seed' command was not finite.");
            return;
        }
        if (d < LONG_MIN) li = LONG_MIN;
        else if (d > LONG_MAX) li = LONG_MAX;
        else li = (long) d;
        c->set->term_current.RandomSeed = li;
        pplfunc_setRandomSeed(li);
    } else if (strcmp_unset && (strcmp(setoption, "seed") == 0)) /* unset seed */
    {
        c->set->term_current.RandomSeed = c->set->term_default.RandomSeed;
        pplfunc_setRandomSeed(c->set->term_current.RandomSeed);
    } else if (strcmp_set && (strcmp(setoption, "size") == 0)) /* set size */
    {
        // The width of the graph
        if (command[PARSE_set_size_width].objType == PPLOBJ_NUM) {
            // The width must be finite
            if (!gsl_finite(command[PARSE_set_size_width].real)) {
                ppl_error(&c->errcontext, ERR_GENERIC, -1, -1,
                          "The width supplied to the 'set size' command was not finite.");
                return;
            }
            sg->width.real = command[PARSE_set_size_width].real;
        }
        // The height of the graph, stored as a ratio to its width
        if (command[PARSE_set_size_height].objType == PPLOBJ_NUM) {
            const double r = command[PARSE_set_size_height].real / sg->width.real;
            // The ratio must be finite, and neither tiny nor huge
            if ((!gsl_finite(r)) || (fabs(r) < 1e-6) || (fabs(r) > 1e4)) {
                ppl_error(&c->errcontext, ERR_GENERIC, -1, -1,
                          "The requested y/x aspect ratios for graphs must be in the range 1e-6 to 10000.");
                return;
            }
            sg->aspect = r;
            sg->AutoAspect = SW_ONOFF_OFF;
        }
        // The depth of the graph, stored as a ratio to its width
        if (command[PARSE_set_size_depth].objType == PPLOBJ_NUM) {
            const double r = command[PARSE_set_size_depth].real / sg->width.real;
            // The ratio must be finite, and neither tiny nor huge
            if ((!gsl_finite(r)) || (fabs(r) < 1e-6) || (fabs(r) > 1e4)) {
                ppl_error(&c->errcontext, ERR_GENERIC, -1, -1,
                          "The requested z/x aspect ratios for graphs must be in the range 1e-6 to 10000.");
                return;
            }
            sg->zaspect = r;
            sg->AutoZAspect = SW_ONOFF_OFF;
        }
        // The aspect ratio of the graph
        if (command[PARSE_set_size_ratio].objType == PPLOBJ_NUM) {
            const double r = command[PARSE_set_size_ratio].real;
            // The ratio must be finite, and neither tiny nor huge
            if ((!gsl_finite(r)) || (fabs(r) < 1e-6) || (fabs(r) > 1e4)) {
                ppl_error(&c->errcontext, ERR_GENERIC, -1, -1,
                          "The requested y/x aspect ratios for graphs must be in the range 1e-6 to 10000.");
                return;
            }
            sg->aspect = r;
            sg->AutoAspect = SW_ONOFF_OFF;
        }
        // The aspect ratio of the depth of the graph
        if (command[PARSE_set_size_zratio].objType == PPLOBJ_NUM) {
            const double r = command[PARSE_set_size_zratio].real;
            // The ratio must be finite, and neither tiny nor huge
            if ((!gsl_finite(r)) || (fabs(r) < 1e-6) || (fabs(r) > 1e4)) {
                ppl_error(&c->errcontext, ERR_GENERIC, -1, -1,
                          "The requested z/x aspect ratios for graphs must be in the range 1e-6 to 10000.");
                return;
            }
            sg->zaspect = r;
            sg->AutoZAspect = SW_ONOFF_OFF;
        }
        // Square graphs
        if (command[PARSE_set_size_square].objType == PPLOBJ_STR) {
            sg->aspect = 1;
            sg->AutoAspect = SW_ONOFF_OFF;
            sg->zaspect = 1;
            sg->AutoZAspect = SW_ONOFF_OFF;
        }
        // The default aspect ratio
        if (command[PARSE_set_size_noratio].objType == PPLOBJ_STR) {
            sg->aspect = c->set->graph_default.aspect;
            sg->AutoAspect = SW_ONOFF_ON;
        }
        // The default depth ratio
        if (command[PARSE_set_size_nozratio].objType == PPLOBJ_STR) {
            sg->zaspect = c->set->graph_default.zaspect;
            sg->AutoZAspect = SW_ONOFF_ON;
        }
    } else if (strcmp_unset && (strcmp(setoption, "size") == 0)) /* unset size */
    {
        sg->width.real = c->set->graph_default.width.real;
        sg->aspect = c->set->graph_default.aspect;
        sg->AutoAspect = c->set->graph_default.AutoAspect;
        sg->zaspect = c->set->graph_default.zaspect;
        sg->AutoZAspect = c->set->graph_default.AutoZAspect;
    } else if (strcmp_set && (strcmp(setoption, "style") == 0)) /* set style data / function */
    {
        const char *type = (char *) command[PARSE_set_style_numbered_dataset_type].auxil;
        withWords *outstyle = (type[0] == 'd') ? &sg->dataStyle : &sg->funcStyle;
        withWords ww_tmp, ww_tmp2;
        ppl_withWordsFromDict(c, in, pl, PARSE_TABLE_set_style_numbered_, 0, &ww_tmp); // this is correct!
        ppl_withWordsMerge(c, &ww_tmp2, &ww_tmp, outstyle, NULL, NULL, NULL, 0);
        ppl_withWordsDestroy(c, &ww_tmp);
        *outstyle = ww_tmp2;
        ppl_withWordsDestroy(c, &ww_tmp2);
    } else if (strcmp_set && (strcmp(setoption, "style_numbered") == 0)) /* set style */
    {
        const double nd = command[PARSE_set_style_numbered_style_set_number].real;
        withWords ww_tmp, ww_tmp2;
        // Style numbers must be within range
        if ((nd < 0) || (nd >= MAX_PLOTSTYLES)) {
            ppl_snprintfTrunc(msg, sizeof(msg), "plot style numbers must be in the range 0-%d", MAX_PLOTSTYLES - 1);
            ppl_error(&c->errcontext, ERR_GENERIC, -1, -1, msg);
            return;
        }
        const int n = (int) floor(nd);
        withWords *outstyle = &(c->set->plot_styles[n]);
        ppl_withWordsFromDict(c, in, pl, PARSE_TABLE_set_style_numbered_, 0, &ww_tmp);
        ppl_withWordsMerge(c, &ww_tmp2, &ww_tmp, outstyle, NULL, NULL, NULL, 0);
        ppl_withWordsDestroy(c, &ww_tmp);
        ppl_withWordsDestroy(c, outstyle);
        *outstyle = ww_tmp2;
    } else if ((strcmp_unset && (strcmp(setoption, "style") == 0)) || /* unset style */
               (strcmp_set && (strcmp(setoption, "nostyle") == 0))) {
        const int dataset_type = strcmp_set ? PARSE_set_nostyle_dataset_type : PARSE_unset_style_dataset_type;
        const int style_ids = strcmp_set ? PARSE_set_nostyle_0style_ids : PARSE_unset_style_0style_ids;
        const int id_style_ids = strcmp_set ? PARSE_set_nostyle_id_0style_ids : PARSE_unset_style_id_0style_ids;

        // "unset style data" and "unset style function" restore the default styles for data and functions
        if (command[dataset_type].objType == PPLOBJ_STR) {
            const char *type = (char *) command[dataset_type].auxil;
            withWords *instyle = (type[0] == 'd') ? &c->set->graph_default.dataStyle : &c->set->graph_default.funcStyle;
            withWords *outstyle = (type[0] == 'd') ? &sg->dataStyle : &sg->funcStyle;
            ppl_withWordsDestroy(c, outstyle);
            ppl_withWordsCpy(c, outstyle, instyle);
        } else {
            int pos = style_ids;
            // Restore each numbered style named to its default
            while (command[pos].objType == PPLOBJ_NUM) {
                pos = (int) round(command[pos].real);
                if (pos <= 0) break;
                const double nd = command[pos + id_style_ids].real;
                // Style numbers must be within range
                if ((nd < 0) || (nd >= MAX_PLOTSTYLES)) {
                    ppl_snprintfTrunc(msg, sizeof(msg), "plot style numbers must be in the range 0-%d",
                                      MAX_PLOTSTYLES - 1);
                    ppl_error(&c->errcontext, ERR_GENERIC, -1, -1, msg);
                    return;
                }
                const int n = (int) floor(nd);
                withWords *outstyle = &(c->set->plot_styles[n]);
                withWords *instyle = &(c->set->plot_styles_default[n]);
                ppl_withWordsDestroy(c, outstyle);
                ppl_withWordsCpy(c, outstyle, instyle);
            }
        }
    } else if (strcmp_set && (strcmp(setoption, "terminal") == 0)) /* set terminal */
    {
        const char *tempstr = (char *) command[PARSE_set_terminal_term].auxil;
        int got = (command[PARSE_set_terminal_term].objType == PPLOBJ_STR);
        if (got)
            c->set->term_current.TermType =
                    ppl_fetchSettingByName(&c->errcontext, tempstr, SW_TERMTYPE_INT, SW_TERMTYPE_STR);

        // Whether bitmap output is antialiased
        tempstr = (char *) command[PARSE_set_terminal_antiali].auxil;
        got = (command[PARSE_set_terminal_antiali].objType == PPLOBJ_STR);
        if (got)
            c->set->term_current.TermAntiAlias =
                    ppl_fetchSettingByName(&c->errcontext, tempstr, SW_ONOFF_INT, SW_ONOFF_STR);

        // Color or monochrome output
        tempstr = (char *) command[PARSE_set_terminal_col].auxil;
        got = (command[PARSE_set_terminal_col].objType == PPLOBJ_STR);
        if (got)
            c->set->term_current.color = ppl_fetchSettingByName(&c->errcontext, tempstr, SW_ONOFF_INT, SW_ONOFF_STR);

        // The resolution of bitmap output
        const double tempdbl = command[PARSE_set_terminal_dpi].real;
        got = (command[PARSE_set_terminal_dpi].objType == PPLOBJ_NUM);
        // A resolution was given
        if (got) {
            // The value must be finite
            if (!gsl_finite(tempdbl)) {
                ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                          "The DPI resolution supplied to the 'set terminal' command was not finite.");
            } else if (tempdbl <= 2.0) {
                ppl_error(&c->errcontext, ERR_GENERIC, -1, -1,
                          "Output image resolutions below two dots per inch are not supported.");
            } else {
                c->set->term_current.dpi = tempdbl;
            }
        }

        // Whether output is enlarged to fill the page
        tempstr = (char *) command[PARSE_set_terminal_enlarge].auxil;
        got = (command[PARSE_set_terminal_enlarge].objType == PPLOBJ_STR);
        if (got)
            c->set->term_current.TermEnlarge =
                    ppl_fetchSettingByName(&c->errcontext, tempstr, SW_ONOFF_INT, SW_ONOFF_STR);

        // Landscape or portrait output
        tempstr = (char *) command[PARSE_set_terminal_land].auxil;
        got = (command[PARSE_set_terminal_land].objType == PPLOBJ_STR);
        if (got)
            c->set->term_current.landscape =
                    ppl_fetchSettingByName(&c->errcontext, tempstr, SW_ONOFF_INT, SW_ONOFF_STR);

        // Whether bitmap output has a transparent background
        tempstr = (char *) command[PARSE_set_terminal_trans].auxil;
        got = (command[PARSE_set_terminal_trans].objType == PPLOBJ_STR);
        if (got)
            c->set->term_current.TermTransparent =
                    ppl_fetchSettingByName(&c->errcontext, tempstr, SW_ONOFF_INT, SW_ONOFF_STR);

        // Whether bitmap output has its colors inverted
        tempstr = (char *) command[PARSE_set_terminal_invert].auxil;
        got = (command[PARSE_set_terminal_invert].objType == PPLOBJ_STR);
        if (got)
            c->set->term_current.TermInvert =
                    ppl_fetchSettingByName(&c->errcontext, tempstr, SW_ONOFF_INT, SW_ONOFF_STR);
    } else if (strcmp_unset && (strcmp(setoption, "terminal") == 0)) /* unset terminal */
    {
        c->set->term_current.color = c->set->term_default.color;
        c->set->term_current.dpi = c->set->term_default.dpi;
        c->set->term_current.landscape = c->set->term_default.landscape;
        c->set->term_current.TermAntiAlias = c->set->term_default.TermAntiAlias;
        c->set->term_current.TermType = c->set->term_default.TermType;
        c->set->term_current.TermEnlarge = c->set->term_default.TermEnlarge;
        c->set->term_current.TermInvert = c->set->term_default.TermInvert;
        c->set->term_current.TermTransparent = c->set->term_default.TermTransparent;
    } else if (strcmp_set && (strcmp(setoption, "texthalign") == 0)) /* set texthalign */
    {
        if (command[PARSE_set_texthalign_left].objType == PPLOBJ_STR) sg->TextHAlign = SW_HALIGN_LEFT;
        if (command[PARSE_set_texthalign_center].objType == PPLOBJ_STR) sg->TextHAlign = SW_HALIGN_CENT;
        if (command[PARSE_set_texthalign_right].objType == PPLOBJ_STR) sg->TextHAlign = SW_HALIGN_RIGHT;
    } else if (strcmp_unset && (strcmp(setoption, "texthalign") == 0)) /* unset texthalign */
    {
        sg->TextHAlign = c->set->graph_default.TextHAlign;
    } else if (strcmp_set && (strcmp(setoption, "textvalign") == 0)) /* set textvalign */
    {
        if (command[PARSE_set_textvalign_top].objType == PPLOBJ_STR) sg->TextVAlign = SW_VALIGN_TOP;
        if (command[PARSE_set_textvalign_center].objType == PPLOBJ_STR) sg->TextVAlign = SW_VALIGN_CENT;
        if (command[PARSE_set_textvalign_bottom].objType == PPLOBJ_STR) sg->TextVAlign = SW_VALIGN_BOT;
    } else if (strcmp_unset && (strcmp(setoption, "textvalign") == 0)) /* unset textvalign */
    {
        sg->TextVAlign = c->set->graph_default.TextVAlign;
    } else if (strcmp_set && (strcmp(setoption, "tics") == 0)) /* set tics */
    {
        const int m = (command[PARSE_set_tics_minor].objType == PPLOBJ_STR);
        const int *ptab = PARSE_TABLE_set_tics_;

        // Set the ticks of the axis named, or of all axes
        if (command[PARSE_unset_tics_axis].objType == PPLOBJ_NUM) {
            const int i = (int) round(command[PARSE_unset_tics_axis].real);
            const int j = (int) round(command[PARSE_unset_tics_axis].exponent[0]);
            char cmd[16];
            ppl_snprintfTrunc(cmd, sizeof(cmd), "%s%c%d", m ? "m" : "", 'x' + j, i);
            // Axis settings cannot be changed for multiplot items which have no axes
            if (!((xa == NULL) || (ya == NULL) || (za == NULL))) {
                pplset_axis *a;
                if (j == 1) a = &ya[i];
                else if (j == 2) a = &za[i];
                else a = &xa[i];
                int *alog = getAxisLog(c, a, 0, xa, ya, za);
                // Set the major ticks, or the minor ticks
                if (!m) {
                    tics_rm(&a->tics);
                    if (setTicks(c, command, ptab, cmd, &(a->tics), &(a->ticsM), &(a->unit),
                                 ((a->MinSet == SW_BOOL_TRUE) || (a->MaxSet == SW_BOOL_TRUE)), (*alog == SW_BOOL_TRUE)))
                        return;
                } else {
                    tics_rm(&a->ticsM);
                    if (setTicks(c, command, ptab, cmd, &(a->ticsM), &(a->tics), &(a->unit),
                                 ((a->MinSet == SW_BOOL_TRUE) || (a->MaxSet == SW_BOOL_TRUE)), (*alog == SW_BOOL_TRUE)))
                        return;
                }
            }
        } else if (!((xa == NULL) || (ya == NULL) || (za == NULL))) {
            // Axis settings cannot be changed for multiplot items which have no axes
            char *cmd = m ? "mtics" : "tics";
            // Set the ticks of all enabled x axes
            for (int i = 0; i < MAX_AXES; i++) {
                pplset_axis *a = &xa[i];
                // Only change axes which are enabled
                if (a->enabled) {
                    int *alog = getAxisLog(c, a, 0, xa, ya, za);
                    // Set the major ticks, or the minor ticks
                    if (!m) {
                        tics_rm(&a->tics);
                        if (setTicks(c, command, ptab, cmd, &(a->tics), &(a->ticsM), &(a->unit),
                                     ((a->MinSet == SW_BOOL_TRUE) || (a->MaxSet == SW_BOOL_TRUE)),
                                     (*alog == SW_BOOL_TRUE)))
                            return;
                    } else {
                        tics_rm(&a->ticsM);
                        if (setTicks(c, command, ptab, cmd, &(a->ticsM), &(a->tics), &(a->unit),
                                     ((a->MinSet == SW_BOOL_TRUE) || (a->MaxSet == SW_BOOL_TRUE)),
                                     (*alog == SW_BOOL_TRUE)))
                            return;
                    }
                }
            }
            // Set the ticks of all enabled y axes
            for (int i = 0; i < MAX_AXES; i++) {
                pplset_axis *a = &ya[i];
                // Only change axes which are enabled
                if (a->enabled) {
                    int *alog = getAxisLog(c, a, 0, xa, ya, za);
                    // Set the major ticks, or the minor ticks
                    if (!m) {
                        tics_rm(&a->tics);
                        if (setTicks(c, command, ptab, cmd, &(a->tics), &(a->ticsM), &(a->unit),
                                     ((a->MinSet == SW_BOOL_TRUE) || (a->MaxSet == SW_BOOL_TRUE)),
                                     (*alog == SW_BOOL_TRUE)))
                            return;
                    } else {
                        tics_rm(&a->ticsM);
                        if (setTicks(c, command, ptab, cmd, &(a->ticsM), &(a->tics), &(a->unit),
                                     ((a->MinSet == SW_BOOL_TRUE) || (a->MaxSet == SW_BOOL_TRUE)),
                                     (*alog == SW_BOOL_TRUE)))
                            return;
                    }
                }
            }
            // Set the ticks of all enabled z axes
            for (int i = 0; i < MAX_AXES; i++) {
                pplset_axis *a = &za[i];
                // Only change axes which are enabled
                if (a->enabled) {
                    int *alog = getAxisLog(c, a, 0, xa, ya, za);
                    // Set the major ticks, or the minor ticks
                    if (!m) {
                        tics_rm(&a->tics);
                        if (setTicks(c, command, ptab, cmd, &(a->tics), &(a->ticsM), &(a->unit),
                                     ((a->MinSet == SW_BOOL_TRUE) || (a->MaxSet == SW_BOOL_TRUE)),
                                     (*alog == SW_BOOL_TRUE)))
                            return;
                    } else {
                        tics_rm(&a->ticsM);
                        if (setTicks(c, command, ptab, cmd, &(a->ticsM), &(a->tics), &(a->unit),
                                     ((a->MinSet == SW_BOOL_TRUE) || (a->MaxSet == SW_BOOL_TRUE)),
                                     (*alog == SW_BOOL_TRUE)))
                            return;
                    }
                }
            }
        }
    } else if (strcmp_unset && (strcmp(setoption, "tics") == 0)) /* unset tics */
    {
        const int m = (command[PARSE_unset_tics_minor].objType == PPLOBJ_STR);

        // Restore the default ticks of the axis named, or of all axes
        if (command[PARSE_unset_tics_axis].objType == PPLOBJ_NUM) {
            const int i = (int) round(command[PARSE_unset_tics_axis].real);
            const int j = (int) round(command[PARSE_unset_tics_axis].exponent[0]);
            // Axis settings cannot be changed for multiplot items which have no axes
            if (!((xa == NULL) || (ya == NULL) || (za == NULL))) {
                // Point to the axis in the requested direction, and to its default settings
                if (j == 1) {
                    pplset_axis *a = &ya[i], *ad = &c->set->YAxesDefault[i];
                    unsetTicks(a, ad, m);
                } else if (j == 2) {
                    pplset_axis *a = &za[i], *ad = &c->set->ZAxesDefault[i];
                    unsetTicks(a, ad, m);
                } else {
                    pplset_axis *a = &xa[i], *ad = &c->set->XAxesDefault[i];
                    unsetTicks(a, ad, m);
                }
            }
        } else if (!((xa == NULL) || (ya == NULL) || (za == NULL))) {
            // Axis settings cannot be changed for multiplot items which have no axes
            // Restore the default ticks of all x axes
            for (int i = 0; i < MAX_AXES; i++) {
                pplset_axis *a = &xa[i], *ad = &c->set->XAxesDefault[i];
                if (a->enabled) { unsetTicks(a, ad, m); }
            }
            // Restore the default ticks of all y axes
            for (int i = 0; i < MAX_AXES; i++) {
                pplset_axis *a = &ya[i], *ad = &c->set->YAxesDefault[i];
                if (a->enabled) { unsetTicks(a, ad, m); }
            }
            // Restore the default ticks of all z axes
            for (int i = 0; i < MAX_AXES; i++) {
                pplset_axis *a = &za[i], *ad = &c->set->ZAxesDefault[i];
                if (a->enabled) { unsetTicks(a, ad, m); }
            }
        }
    } else if (strcmp_set && (strcmp(setoption, "timezone") == 0)) /* set timezone */
    {
        const char *tempstr = (char *) command[PARSE_set_timezone_timezone].auxil;
        snprintf(c->set->term_current.timezone, FNAME_LENGTH, "%s", tempstr);
        c->set->term_current.timezone[FNAME_LENGTH - 1] = '\0';
    } else if (strcmp_unset && (strcmp(setoption, "timezone") == 0)) /* unset timezone */
    {
        ppl_snprintfTrunc(c->set->term_current.timezone, sizeof(c->set->term_current.timezone), "%s",
                          c->set->term_default.timezone);
    } else if (strcmp_set && (strcmp(setoption, "title") == 0)) /* set title */
    {
        // Set the title of the graph
        if (command[PARSE_set_title_title].objType == PPLOBJ_STR) {
            char *tempstr = (char *) command[PARSE_set_title_title].auxil;
            strncpy(sg->title, tempstr, FNAME_LENGTH - 1);
            sg->title[FNAME_LENGTH - 1] = '\0';
        }
        if (command[PARSE_set_title_offset].objType == PPLOBJ_NUM)
            sg->TitleXOff.real = command[PARSE_set_title_offset].real;
        if (command[PARSE_set_title_offset + 1].objType == PPLOBJ_NUM)
            sg->TitleYOff.real = command[PARSE_set_title_offset + 1].real;
    } else if (strcmp_unset && (strcmp(setoption, "title") == 0)) /* unset title */
    {
        strncpy(sg->title, c->set->graph_default.title, FNAME_LENGTH - 1);
        sg->title[FNAME_LENGTH - 1] = '\0';
        sg->TitleXOff = c->set->graph_default.TitleXOff;
        sg->TitleYOff = c->set->graph_default.TitleYOff;
    } else if (strcmp_set && (strcmp(setoption, "trange") == 0)) /* set trange */
    {
        // Set the range of t, unless only "reverse" was given
        if (command[PARSE_set_trange_range].objType == PPLOBJ_STR) {
            pplObj *min = &command[PARSE_set_trange_min];
            pplObj *max = &command[PARSE_set_trange_max];
            if ((min->objType != PPLOBJ_NUM)) min = &sg->Tmin;
            if ((max->objType != PPLOBJ_NUM)) max = &sg->Tmax;
            // The minimum must be finite
            if ((!gsl_finite(min->real))) {
                ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                          "The range supplied to the 'set trange' command had non-finite limits.");
                return;
            }
            // The maximum must be finite
            if ((!gsl_finite(max->real))) {
                ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                          "The range supplied to the 'set trange' command had non-finite limits.");
                return;
            }
            // The minimum and maximum must have the same units
            if ((!ppl_unitsDimEqual(min, max))) {
                ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                          "Attempt to set trange with dimensionally incompatible minimum and maximum.");
                return;
            }
            sg->Tmin = *min;
            sg->Tmax = *max;
        }
        // Reverse the range
        if (command[PARSE_set_trange_reverse].objType == PPLOBJ_STR) {
            pplObj tmp = sg->Tmin;
            sg->Tmin = sg->Tmax;
            sg->Tmax = tmp;
        }
        sg->USE_T_or_uv = 1;
    } else if (strcmp_unset && (strcmp(setoption, "trange") == 0)) /* unset trange */
    {
        sg->USE_T_or_uv = c->set->graph_default.USE_T_or_uv;
        sg->Tmin = c->set->graph_default.Tmin;
        sg->Tmax = c->set->graph_default.Tmax;
    } else if (strcmp_set && (strcmp(setoption, "unit") == 0)) /* set unit */
    {
        char *tempstr2 = NULL, *tempstr3 = NULL;

        // Whether units are written in full or abbreviated
        char *tempstr = (char *) command[PARSE_set_unit_abbrev].auxil;
        int got = (command[PARSE_set_unit_abbrev].objType == PPLOBJ_STR);
        if (got)
            c->set->term_current.UnitDisplayAbbrev =
                    ppl_fetchSettingByName(&c->errcontext, tempstr, SW_ONOFF_INT, SW_ONOFF_STR);

        // Whether angles are shown in radians or degrees
        tempstr = (char *) command[PARSE_set_unit_angle].auxil;
        got = (command[PARSE_set_unit_angle].objType == PPLOBJ_STR);
        if (got)
            c->set->term_current.UnitAngleDimless =
                    ppl_fetchSettingByName(&c->errcontext, tempstr, SW_ONOFF_INT, SW_ONOFF_STR);

        // Whether SI prefixes are used
        tempstr = (char *) command[PARSE_set_unit_prefix].auxil;
        got = (command[PARSE_set_unit_prefix].objType == PPLOBJ_STR);
        if (got)
            c->set->term_current.UnitDisplayPrefix =
                    ppl_fetchSettingByName(&c->errcontext, tempstr, SW_ONOFF_INT, SW_ONOFF_STR);

        // The unit scheme, e.g. SI or imperial
        tempstr = (char *) command[PARSE_set_unit_scheme].auxil;
        got = (command[PARSE_set_unit_scheme].objType == PPLOBJ_STR);
        if (got)
            c->set->term_current.UnitScheme =
                    ppl_fetchSettingByName(&c->errcontext, tempstr, SW_UNITSCH_INT, SW_UNITSCH_STR);

        // Preferred units, to add or to remove
        const int got2 = (command[PARSE_set_unit_preferred_unit].objType == PPLOBJ_EXP);
        if (got2) tempstr2 = ((pplExpr *) command[PARSE_set_unit_preferred_unit].auxil)->ascii;
        const int got3 = (command[PARSE_set_unit_unpreferred_unit].objType == PPLOBJ_EXP);
        if (got3) tempstr3 = ((pplExpr *) command[PARSE_set_unit_unpreferred_unit].auxil)->ascii;

        // Add or remove preferred units
        if (got2 || got3) {
            char *buf = (char *) malloc(LSTR_LENGTH);
            PreferredUnit *pu;
            if (buf == NULL) {
                ppl_error(&c->errcontext, ERR_MEMORY, -1, -1, "Out of memory.");
            } else
                // Parse the unit to add (i == 0), then the unit to remove (i == 1)
                for (int i = 0; i < 2; i++) {
                    int errpos = -1;
                    // Parse the unit to add
                    if (i == 0) {
                        if (!got2) continue;
                        tempstr = tempstr2;
                    } else {
                        if (!got3) continue;
                        tempstr = tempstr3;
                    }
                    ppl_newPreferredUnit(c, &pu, tempstr, 0, &errpos, buf);
                    // Report a unit which could not be parsed
                    if (errpos >= 0) {
                        ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1, buf);
                        free(pu);
                        pu = NULL;
                        continue;
                    }

                    // Remove any preferred unit which is dimensionally equal to new preferred unit
                    {
                        int didWork = 1;
                        // Remove any preferred unit which matches the one being added or removed, repeating until none
                        // are left
                        while (didWork) {
                            listIterator *listiter = ppl_listIterateInit(c->unit_PreferredUnits);
                            didWork = 0;
                            // Look through the list of preferred units
                            while (listiter != NULL) {
                                const PreferredUnit *pui = (PreferredUnit *) listiter->data;
                                if (ppl_unitsDimEqual(&pui->value, &pu->value) &&
                                    (pui->value.tempType == pu->value.tempType)) {
                                    ppl_listRemove(c->unit_PreferredUnits, (void *) pui);
                                    didWork = 1;
                                    break;
                                }
                                ppl_listIterate(&listiter);
                            }
                        }
                    }

                    // Add new preferred unit
                    if (i == 0) ppl_listAppendCpy(c->unit_PreferredUnits, (void *) pu, sizeof(PreferredUnit));
                    free(pu);
                    pu = NULL;
                }
            free(buf);
            buf = NULL;
        }

        // set unit of length meter
        {
            int pos = PARSE_set_unit_preferred_units;
            // Set the unit used to display each quantity named, e.g. "set unit of length miles"
            while (command[pos].objType == PPLOBJ_NUM) {
                int i = 0, j = 0, k = 0, l = 0, m = 0;
                int p = 0;
                int pp = 0;
                const char *unit;
                pos = (int) round(command[pos].real);
                if (pos <= 0) break;
                const char *quantity = (char *) command[pos + PARSE_set_unit_quantity_preferred_units].auxil;
                unit = (char *) command[pos + PARSE_set_unit_unit_preferred_units].auxil;
                // Search the unit database for a unit of the requested quantity with the requested name, with any SI
                // prefix it may take
                for (j = 0; j < c->unit_pos; j++) {
                    if (i > 1) i = 1;
                    if ((c->unit_database[j].quantity != NULL) &&
                        (ppl_strCmpNoCase(c->unit_database[j].quantity, quantity) == 0)) {
                        i = 2;
                        c->unit_database[j].userSel = 0;
                    }

                    // Skip units for other quantities
                    if (pp != 0) continue;
                    int multiplier = 8;
                    if ((k = ppl_unitNameCmp(unit, c->unit_database[j].nameAp, 1)) != 0) p = 1;
                    else if ((k = ppl_unitNameCmp(unit, c->unit_database[j].nameAs, 1)) != 0) p = 1;
                    else if ((k = ppl_unitNameCmp(unit, c->unit_database[j].nameFp, 0)) != 0) p = 1;
                    else if ((k = ppl_unitNameCmp(unit, c->unit_database[j].nameFs, 0)) != 0) p = 1;
                    else if ((k = ppl_unitNameCmp(unit, c->unit_database[j].nameFp, 0)) != 0) p = 1;
                    else if ((k = ppl_unitNameCmp(unit, c->unit_database[j].alt1, 0)) != 0) p = 1;
                    else if ((k = ppl_unitNameCmp(unit, c->unit_database[j].alt2, 0)) != 0) p = 1;
                    else if ((k = ppl_unitNameCmp(unit, c->unit_database[j].alt3, 0)) != 0) p = 1;
                    else if ((k = ppl_unitNameCmp(unit, c->unit_database[j].alt4, 0)) != 0) p = 1;
                    // Try each SI prefix which the unit may take
                    else {
                        for (l = c->unit_database[j].minPrefix / 3 + 8; l <= c->unit_database[j].maxPrefix / 3 + 8;
                             l++) {
                            if (l == 8) continue;
                            for (k = 0; ((SIprefixes_full[l][k] != '\0') &&
                                         (toupper(SIprefixes_full[l][k]) == toupper(unit[k])));
                                 k++);
                            // Compare the rest of the name with the unit's full name
                            if (SIprefixes_full[l][k] == '\0') {
                                // A match
                                if ((m = ppl_unitNameCmp(unit + k, c->unit_database[j].nameFp, 0)) != 0) {
                                    p = 1;
                                    k += m;
                                    multiplier = l;
                                    break;
                                } else if ((m = ppl_unitNameCmp(unit + k, c->unit_database[j].nameFs, 0)) != 0) {
                                    p = 1;
                                    k += m;
                                    multiplier = l;
                                    break;
                                } else if ((m = ppl_unitNameCmp(unit + k, c->unit_database[j].alt1, 0)) != 0) {
                                    p = 1;
                                    k += m;
                                    multiplier = l;
                                    break;
                                } else if ((m = ppl_unitNameCmp(unit + k, c->unit_database[j].alt2, 0)) != 0) {
                                    p = 1;
                                    k += m;
                                    multiplier = l;
                                    break;
                                } else if ((m = ppl_unitNameCmp(unit + k, c->unit_database[j].alt3, 0)) != 0) {
                                    p = 1;
                                    k += m;
                                    multiplier = l;
                                    break;
                                } else if ((m = ppl_unitNameCmp(unit + k, c->unit_database[j].alt4, 0)) != 0) {
                                    p = 1;
                                    k += m;
                                    multiplier = l;
                                    break;
                                }
                            }
                            k = ppl_unitPrefixCmp(unit, l);
                            // Compare the rest of the name with the unit's abbreviation
                            if (k > 0) {
                                // A match
                                if ((m = ppl_unitNameCmp(unit + k, c->unit_database[j].nameAp, 1)) != 0) {
                                    p = 1;
                                    k += m;
                                    multiplier = l;
                                    break;
                                } else if ((m = ppl_unitNameCmp(unit + k, c->unit_database[j].nameAs, 1)) != 0) {
                                    p = 1;
                                    k += m;
                                    multiplier = l;
                                    break;
                                }
                            }
                        }
                    }
                    if (p == 0) continue;
                    // Report a unit which was not found, or is not a unit of the quantity named
                    if (i != 2) {
                        // The unit exists, but measures some other quantity
                        if ((c->unit_database[j].quantity != NULL) && (c->unit_database[j].quantity[0] != '\0')) {
                            ppl_snprintfTrunc(msg, sizeof(msg), "'%s' is not a unit of '%s', but of '%s'.", unit,
                                              quantity, c->unit_database[j].quantity);
                            ppl_error(&c->errcontext, ERR_GENERIC, -1, -1, msg);
                        } else {
                            ppl_snprintfTrunc(msg, sizeof(msg), "'%s' is not a unit of '%s'.", unit, quantity);
                            ppl_error(&c->errcontext, ERR_GENERIC, -1, -1, msg);
                        }
                    }
                    c->unit_database[j].userSel = 1;
                    c->unit_database[j].userSelPrefix = multiplier;
                    pp = 1;
                }
                // No units of this quantity exist
                if (i == 0) {
                    ppl_snprintfTrunc(msg, sizeof(msg), "No such quantity as a '%s'.", quantity);
                    ppl_error(&c->errcontext, ERR_GENERIC, -1, -1, msg);
                }
                // No unit of this name exists
                if (p == 0) {
                    ppl_snprintfTrunc(msg, sizeof(msg), "No such unit as a '%s'.", unit);
                    ppl_error(&c->errcontext, ERR_GENERIC, -1, -1, msg);
                }
            }
        }
    } else if (strcmp_unset && (strcmp(setoption, "unit") == 0)) /* unset unit */
    {
        c->set->term_current.UnitAngleDimless = c->set->term_default.UnitAngleDimless;
        c->set->term_current.UnitDisplayAbbrev = c->set->term_default.UnitDisplayAbbrev;
        c->set->term_current.UnitDisplayPrefix = c->set->term_default.UnitDisplayPrefix;
        c->set->term_current.UnitScheme = c->set->term_default.UnitScheme;
        for (i = 0; i < c->unit_pos; i++) c->unit_database[i].userSel = 0;
        ppl_listFree(c->unit_PreferredUnits);
        c->unit_PreferredUnits = ppl_listCpy(c->unit_PreferredUnits_default, 1, sizeof(PreferredUnit));
    } else if (strcmp_unset && (strcmp(setoption, "unit_of") == 0)) /* unset unit of */
    {
        const char *quantity = (char *) command[PARSE_unset_unit_preferred_quantity].auxil;
        for (i = 0; i < c->unit_pos; i++)
            if ((c->unit_database[i].quantity != NULL) &&
                (ppl_strCmpNoCase(c->unit_database[i].quantity, quantity) == 0))
                c->unit_database[i].userSel = 0;
    } else if (strcmp_unset && (strcmp(setoption, "unit_preferred") == 0)) /* unset unit preferred */
    {
        ppl_listFree(c->unit_PreferredUnits);
        c->unit_PreferredUnits = ppl_listCpy(c->unit_PreferredUnits_default, 1, sizeof(PreferredUnit));
    } else if (strcmp_unset && (strcmp(setoption, "unit_angle") == 0)) /* unset unit angle */
    {
        c->set->term_current.UnitAngleDimless = c->set->term_default.UnitAngleDimless;
    } else if (strcmp_unset && (strcmp(setoption, "unit_display") == 0)) /* unset unit display */
    {
        c->set->term_current.UnitDisplayAbbrev = c->set->term_default.UnitDisplayAbbrev;
        c->set->term_current.UnitDisplayPrefix = c->set->term_default.UnitDisplayPrefix;
    } else if (strcmp_unset && (strcmp(setoption, "unit_scheme") == 0)) /* unset unit scheme */
    {
        c->set->term_current.UnitScheme = c->set->term_default.UnitScheme;
    } else if (strcmp_set && (strcmp(setoption, "urange") == 0)) /* set urange */
    {
        // Set the range of u, unless only "reverse" was given
        if (command[PARSE_set_urange_range].objType == PPLOBJ_STR) {
            pplObj *min = &command[PARSE_set_urange_min];
            pplObj *max = &command[PARSE_set_urange_max];
            if ((min->objType != PPLOBJ_NUM)) min = &sg->Umin;
            if ((max->objType != PPLOBJ_NUM)) max = &sg->Umax;
            // The minimum must be finite
            if ((!gsl_finite(min->real))) {
                ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                          "The range supplied to the 'set urange' command had non-finite limits.");
                return;
            }
            // The maximum must be finite
            if ((!gsl_finite(max->real))) {
                ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                          "The range supplied to the 'set urange' command had non-finite limits.");
                return;
            }
            // The minimum and maximum must have the same units
            if ((!ppl_unitsDimEqual(min, max))) {
                ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                          "Attempt to set urange with dimensionally incompatible minimum and maximum.");
                return;
            }
            sg->Umin = *min;
            sg->Umax = *max;
        }
        // Reverse the range
        if (command[PARSE_set_urange_reverse].objType == PPLOBJ_STR) {
            pplObj tmp = sg->Umin;
            sg->Umin = sg->Umax;
            sg->Umax = tmp;
        }
        sg->USE_T_or_uv = 0;
    } else if (strcmp_unset && (strcmp(setoption, "urange") == 0)) /* unset urange */
    {
        sg->USE_T_or_uv = c->set->graph_default.USE_T_or_uv;
        sg->Umin = c->set->graph_default.Umin;
        sg->Umax = c->set->graph_default.Umax;
    } else if (strcmp_set && (strcmp(setoption, "vrange") == 0)) /* set vrange */
    {
        // Set the range of v, unless only "reverse" was given
        if (command[PARSE_set_vrange_range].objType == PPLOBJ_STR) {
            pplObj *min = &command[PARSE_set_vrange_min];
            pplObj *max = &command[PARSE_set_vrange_max];
            if ((min->objType != PPLOBJ_NUM)) min = &sg->Tmin;
            if ((max->objType != PPLOBJ_NUM)) max = &sg->Tmax;
            // The minimum must be finite
            if ((!gsl_finite(min->real))) {
                ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                          "The range supplied to the 'set vrange' command had non-finite limits.");
                return;
            }
            // The maximum must be finite
            if ((!gsl_finite(max->real))) {
                ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                          "The range supplied to the 'set vrange' command had non-finite limits.");
                return;
            }
            // The minimum and maximum must have the same units
            if ((!ppl_unitsDimEqual(min, max))) {
                ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                          "Attempt to set vrange with dimensionally incompatible minimum and maximum.");
                return;
            }
            sg->Vmin = *min;
            sg->Vmax = *max;
        }
        // Reverse the range
        if (command[PARSE_set_vrange_reverse].objType == PPLOBJ_STR) {
            pplObj tmp = sg->Vmin;
            sg->Vmin = sg->Vmax;
            sg->Vmax = tmp;
        }
        sg->USE_T_or_uv = 0;
    } else if (strcmp_unset && (strcmp(setoption, "vrange") == 0)) /* unset vrange */
    {
        sg->USE_T_or_uv = c->set->graph_default.USE_T_or_uv;
        sg->Vmin = c->set->graph_default.Vmin;
        sg->Vmax = c->set->graph_default.Vmax;
    } else if (strcmp_set && (strcmp(setoption, "view") == 0)) /* set view */
    {
        // The angle of rotation in the xy plane
        if (command[PARSE_set_view_xy_angle].objType == PPLOBJ_NUM) {
            const double d = command[PARSE_set_view_xy_angle].real;
            // The value must be finite
            if (!gsl_finite(d)) {
                ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                          "The viewing angles supplied to the 'set view' command were not finite.");
                return;
            }
            sg->XYview.real = d;
        }
        // The angle of rotation in the yz plane
        if (command[PARSE_set_view_yz_angle].objType == PPLOBJ_NUM) {
            const double d = command[PARSE_set_view_yz_angle].real;
            // The value must be finite
            if (!gsl_finite(d)) {
                ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                          "The viewing angles supplied to the 'set view' command were not finite.");
                return;
            }
            sg->YZview.real = d;
        }
        sg->XYview.real = fmod(sg->XYview.real, 2 * M_PI);
        sg->YZview.real = fmod(sg->YZview.real, 2 * M_PI);
        while (sg->XYview.real < 0.0) sg->XYview.real += 2 * M_PI;
        while (sg->YZview.real < 0.0) sg->YZview.real += 2 * M_PI;
    } else if (strcmp_unset && (strcmp(setoption, "view") == 0)) /* unset view */
    {
        sg->XYview.real = c->set->graph_default.XYview.real;
        sg->YZview.real = c->set->graph_default.YZview.real;
    } else if (strcmp_set && (strcmp(setoption, "width") == 0)) /* set width */
    {
        // The width of the graph
        if (command[PARSE_set_width_width].objType == PPLOBJ_NUM) {
            // The width must be finite
            if (!gsl_finite(command[PARSE_set_width_width].real)) {
                ppl_error(&c->errcontext, ERR_GENERIC, -1, -1,
                          "The width supplied to the 'set width' command was not finite.");
                return;
            }
            sg->width.real = command[PARSE_set_width_width].real;
        }
    } else if (strcmp_unset && (strcmp(setoption, "width") == 0)) /* unset width */
    {
        sg->width.real = c->set->graph_default.width.real;
    } else if (strcmp_set && (strcmp(setoption, "viewer") == 0)) /* set viewer */
    {
        int changedViewer = 0;
        // The default viewer, or a custom command
        if (command[PARSE_set_viewer_auto_viewer].objType == PPLOBJ_STR) {
            const int viewerOld = c->set->term_current.viewer;
            if (strcmp(GHOSTVIEW_COMMAND, "/bin/false") != 0) c->set->term_current.viewer = SW_VIEWER_GV;
            else if (strcmp(GGV_COMMAND, "/bin/false") != 0) c->set->term_current.viewer = SW_VIEWER_GGV;
            else c->set->term_current.viewer = SW_VIEWER_NULL;
            changedViewer = (viewerOld != c->set->term_current.viewer);
        } else {
            const char *nv = (char *) command[PARSE_set_viewer_viewer].auxil;
            // Switching to a custom viewer
            if (c->set->term_current.viewer != SW_VIEWER_CUSTOM) {
                changedViewer = 1;
                c->set->term_current.viewer = SW_VIEWER_CUSTOM;
            }
            // Changing the custom viewer's command
            if (strcmp(c->set->term_current.ViewerCmd, nv) != 0) {
                changedViewer = 1;
                snprintf(c->set->term_current.ViewerCmd, FNAME_LENGTH, "%s", nv);
            }
            c->set->term_current.ViewerCmd[FNAME_LENGTH - 1] = '\0';
        }
        if (changedViewer) pplcsp_sendCommand(c, "A\n"); // Clear away SingleWindow viewer
    } else if (strcmp_unset && (strcmp(setoption, "viewer") == 0)) /* unset viewer */
    {
        const int changedViewer = ((c->set->term_current.viewer != c->set->term_default.viewer) ||
                                   (strcmp(c->set->term_current.ViewerCmd, c->set->term_default.ViewerCmd) != 0));
        c->set->term_current.viewer = c->set->term_default.viewer;
        ppl_snprintfTrunc(c->set->term_current.ViewerCmd, sizeof(c->set->term_current.ViewerCmd), "%s",
                          c->set->term_default.ViewerCmd);
        if (changedViewer) pplcsp_sendCommand(c, "A\n"); // Clear away SingleWindow viewer
    } else if (strcmp(setoption, "xformat") == 0) /* set xformat | unset xformat */
    {
        int i, j;
        // Read the axis number and direction
        if (strcmp_set) {
            i = (int) round(command[PARSE_set_xformat_axis].real);
            j = (int) round(command[PARSE_set_xformat_axis].exponent[0]);
        } else {
            i = (int) round(command[PARSE_unset_xformat_axis].real);
            j = (int) round(command[PARSE_unset_xformat_axis].exponent[0]);
        }
        // Axis settings cannot be changed for multiplot items which have no axes
        if (!((xa == NULL) || (ya == NULL) || (za == NULL))) {
            pplset_axis *a, *ad;
            // Point to the axis, and to its default settings
            if (j == 1) {
                a = &ya[i];
                ad = &c->set->YAxesDefault[i];
            } else if (j == 2) {
                a = &za[i];
                ad = &c->set->ZAxesDefault[i];
            } else {
                a = &xa[i];
                ad = &c->set->XAxesDefault[i];
            }

            // Set the format, or restore the default
            if (strcmp_set) {
                a->enabled = 1;
                // Store the expression which formats the tick labels
                if (command[PARSE_set_xformat_format_string].objType == PPLOBJ_EXP) {
                    // Free the old format expression
                    if (a->format != NULL) {
                        pplExpr_free((pplExpr *) a->format);
                        a->format = NULL;
                    }
                    a->format = (void *) pplExpr_cpy((pplExpr *) command[PARSE_set_xformat_format_string].auxil);
                }
                // Return to automatically formatted tick labels
                if (command[PARSE_set_xformat_auto_format].objType == PPLOBJ_STR) {
                    // Free the old format expression
                    if (a->format != NULL) {
                        pplExpr_free((pplExpr *) a->format);
                        a->format = NULL;
                    }
                }
                // Set the orientation of the tick labels
                if (command[PARSE_set_xformat_orient].objType == PPLOBJ_STR) {
                    a->TickLabelRotation =
                            ppl_fetchSettingByName(&c->errcontext, (char *) command[PARSE_set_xformat_orient].auxil,
                                                   SW_TICLABDIR_INT, SW_TICLABDIR_STR);
                    a->TickLabelRotate = ad->TickLabelRotate;
                }
                // Set the angle of rotated tick labels
                if (command[PARSE_set_xformat_rotation].objType == PPLOBJ_NUM) {
                    const double r = command[PARSE_set_xformat_rotation].real;
                    // The angle must be finite
                    if (!gsl_finite(r)) {
                        ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                                  "The rotation angle supplied to the 'set format' command was not finite.");
                        return;
                    }
                    a->TickLabelRotate =
                            r; // TickLabelRotation will already have been set by "rotate" keyword mapping to "orient"
                }
            } else {
                // Free the format expression
                if (a->format != NULL) {
                    pplExpr_free((pplExpr *) a->format);
                    a->format = NULL;
                }
                a->format = (void *) pplExpr_cpy((pplExpr *) ad->format);
                a->TickLabelRotation = ad->TickLabelRotation;
                a->TickLabelRotate = ad->TickLabelRotate;
            }
        }
    } else if (strcmp(setoption, "xlabel") == 0) /* set xlabel */
    {
        const int i = (int) round(command[strcmp_set ? PARSE_set_xlabel_axis : PARSE_unset_xlabel_axis].real);
        const int j = (int) round(command[strcmp_set ? PARSE_set_xlabel_axis : PARSE_unset_xlabel_axis].exponent[0]);
        // Axis settings cannot be changed for multiplot items which have no axes
        if (!((xa == NULL) || (ya == NULL) || (za == NULL))) {
            pplset_axis *a;
            if (j == 1) a = &ya[i];
            else if (j == 2) a = &za[i];
            else a = &xa[i];

            // Set the label, or restore the default
            if (strcmp_set) {
                a->enabled = 1;
                // Set the text of the label
                if (command[PARSE_set_xlabel_label_text].objType == PPLOBJ_STR) {
                    char *in = (char *) command[PARSE_set_xlabel_label_text].auxil;
                    char *l = (char *) malloc(strlen(in) + 1);
                    if (l != NULL) strcpy(l, in);
                    // Free the old label
                    free(a->label);
                    a->label = NULL;
                    a->label = l;
                }
                // Set the angle of the label
                if (command[PARSE_set_xlabel_rotation].objType == PPLOBJ_NUM) {
                    const double r = command[PARSE_set_xlabel_rotation].real;
                    // The angle must be finite
                    if (!gsl_finite(r)) {
                        ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                                  "The rotation angle supplied to the set axis label command was not finite.");
                        return;
                    }
                    a->LabelRotate = r;
                }
            } else {
                char *in = c->set->axis_default.label;
                char *l = (in == NULL) ? NULL : (char *) malloc(strlen(in) + 1);
                if (l != NULL) strcpy(l, in);
                // Free the label
                free(a->label);
                a->label = NULL;
                a->label = l;
                a->LabelRotate = c->set->axis_default.LabelRotate;
            }
        }
    } else if (strcmp(setoption, "range") == 0) /* set xrange | unset xrange */
    {
        int i, j;
        // Read the axis number and direction
        if (strcmp_set) {
            i = (int) round(command[PARSE_set_range_axis].real);
            j = (int) round(command[PARSE_set_range_axis].exponent[0]);
        } else {
            i = (int) round(command[PARSE_unset_range_axis].real);
            j = (int) round(command[PARSE_unset_range_axis].exponent[0]);
        }
        // Axis settings cannot be changed for multiplot items which have no axes
        if (!((xa == NULL) || (ya == NULL) || (za == NULL))) {
            pplset_axis *a, *ad;
            // Point to the axis, and to its default settings
            if (j == 1) {
                a = &ya[i];
                ad = &c->set->YAxesDefault[i];
            } else if (j == 2) {
                a = &za[i];
                ad = &c->set->ZAxesDefault[i];
            } else {
                a = &xa[i];
                ad = &c->set->XAxesDefault[i];
            }
            pplObj unitOld = a->unit;

            // Set the range, or restore the default
            if (strcmp_set) {
                pplObj *min = &command[PARSE_set_range_min], d1, d2;
                pplObj *max = &command[PARSE_set_range_max];
                const int mina = (command[PARSE_set_range_minauto].objType == PPLOBJ_STR);
                const int maxa = (command[PARSE_set_range_maxauto].objType == PPLOBJ_STR);
                if (command[PARSE_set_range_reverse].objType == PPLOBJ_STR) a->RangeReversed = 1;
                if (command[PARSE_set_range_noreverse].objType == PPLOBJ_STR) a->RangeReversed = 0;
                // If no minimum was given, keep the old one
                if ((!mina) && (min->objType != PPLOBJ_NUM) && (a->MinSet == SW_BOOL_TRUE)) {
                    min = &d1;
                    d1 = a->unit;
                    d1.real = a->min;
                }
                // If no maximum was given, keep the old one
                if ((!maxa) && (max->objType != PPLOBJ_NUM) && (a->MaxSet == SW_BOOL_TRUE)) {
                    max = &d2;
                    d2 = a->unit;
                    d2.real = a->max;
                }
                // The minimum must be finite
                if ((min->objType == PPLOBJ_NUM) && (!gsl_finite(min->real))) {
                    ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                              "The range supplied to the 'set range' command had non-finite limits.");
                    return;
                }
                // The maximum must be finite
                if ((max->objType == PPLOBJ_NUM) && (!gsl_finite(max->real))) {
                    ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                              "The range supplied to the 'set range' command had non-finite limits.");
                    return;
                }
                // The minimum and maximum must have the same units
                if ((min->objType == PPLOBJ_NUM) && (max->objType == PPLOBJ_NUM) && (!ppl_unitsDimEqual(min, max))) {
                    ppl_error(&c->errcontext, ERR_NUMERICAL, -1, -1,
                              "Attempt to set range with dimensionally incompatible minimum and maximum.");
                    return;
                }
                // Store the minimum; it sets the units of the axis
                if (min->objType == PPLOBJ_NUM) {
                    a->unit = *min;
                    a->min = min->real;
                    a->MinSet = SW_BOOL_TRUE;
                }
                // Store the maximum; it sets the units of the axis
                if (max->objType == PPLOBJ_NUM) {
                    a->unit = *max;
                    a->max = max->real;
                    a->MaxSet = SW_BOOL_TRUE;
                }
                // An automatic minimum
                if (mina) {
                    a->MinSet = SW_BOOL_FALSE;
                    a->min = ad->min;
                }
                // An automatic maximum
                if (maxa) {
                    a->MaxSet = SW_BOOL_FALSE;
                    a->max = ad->max;
                }
                a->enabled = 1;
            } else {
                a->unit = ad->unit;
                a->max = ad->max;
                a->MaxSet = ad->MaxSet;
                a->min = ad->min;
                a->MinSet = ad->MinSet;
                a->RangeReversed = ad->RangeReversed;
            }

            // Check whether ticks need removing, if units of axis have changed
            const pplObj *unitNew = &a->unit;
            // If the units of the axis have changed, its ticks no longer apply
            if (!ppl_unitsDimEqual(unitNew, &unitOld)) {
                tics_rm(&a->tics);
                tics_rm(&a->ticsM);
            }
        }
    } else {
        ppl_snprintfTrunc(msg, sizeof(msg), "Pyxplot's set command could not find handler for the set option <%s>.",
                          setoption);
        ppl_error(&c->errcontext, ERR_INTERNAL, -1, -1, msg);
    }

    // The setting has been changed
    return;
}
