// eps_plot_ticking_steps.c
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

// One of the algorithms for placing ticks automatically along an axis, chosen by eps_plot_ticking.c. It is used for
// axes whose format expression yields labels which change in discrete steps, the most important example being axes which
// show times and dates. Ticks are placed at the points where the steps occur, for example at the start of a year, a
// month or an hour.
//
// The algorithm knows nothing about calendars, other than the names of months and days of the week. It works as
// follows:
//
// 1. The label is evaluated at a large number of points along the axis, and each label is split into "tokens", each of
//    which is a number, the name of a month or weekday, or some other piece of text. For example, "3 Jan 2012" has
//    three tokens which change along the axis.
//
// 2. Each token is studied to see whether it counts through a repeating cycle, as minutes do from 0 to 59. Such tokens
//    are best marked at intervals which divide the cycle into equal parts, e.g. every 15 minutes. The days of the month
//    are an irregular cycle, whose length varies. Other numbers, such as years, are best marked at multiples of 1, 2
//    or 5 times powers of ten.
//
// 3. This yields a list of possible schemes, each of which places ticks wherever a particular token passes a multiple
//    of a particular interval. We choose the one which yields the most labels that fit along the axis. Minor ticks are
//    placed using the finest scheme which includes all of the major ticks.
//
// 4. The point where each step occurs is located precisely by bisection, taking care that the label shown is the one
//    which applies immediately after the step.

#define _PPL_EPS_PLOT_TICKING_STEPS_C 1

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <math.h>

#include <gsl/gsl_math.h>

#include "coreUtils/errorReport.h"
#include "coreUtils/memAlloc.h"
#include "expressions/expCompile_fns.h"
#include "expressions/expEval.h"
#include "expressions/traceback_fns.h"
#include "mathsTools/dcfmath.h"
#include "stringTools/asciidouble.h"
#include "settings/axes_fns.h"
#include "settings/settings.h"
#include "settings/settingTypes.h"
#include "userspace/calendars.h"
#include "userspace/context.h"
#include "userspace/contextVarDef.h"
#include "userspace/garbageCollector.h"
#include "userspace/pplObj_fns.h"

#include "epsMaker/eps_plot_ticking.h"
#include "epsMaker/eps_plot_ticking_auto.h"
#include "epsMaker/eps_plot_ticking_steps.h"

#define MAX_ARGS    32    /* Maximum number of substitution arguments in the format which we analyse */
#define MAX_TOKENS  24    /* Maximum number of tokens in a label */
#define MAX_SCHEMES 512   /* Maximum number of schemes for placing ticks which we consider */
#define MIN_SAMPLES 1200  /* Minimum number of points along the axis at which labels are sampled */
#define MAX_SAMPLES 4000  /* Maximum number of points along the axis at which labels are sampled */
#define N_PROBE     300   /* Number of points at which labels are sampled beyond each end of the axis */
#define N_CLASSIFY  240   /* Number of points at which arguments are sampled when testing whether they have steps */
#define MAX_RESETS  16    /* Maximum number of times we look at a cycle repeating */
#define TICK_GAP_MINOR 0.0035 /* Minimum distance between minor ticks (metres) */

// Types of token which labels are split into
#define TOK_NUMBER  1
#define TOK_MONTH   2
#define TOK_WEEKDAY 3
#define TOK_TEXT    4

// The label at a point on the axis
typedef struct {
    double pos;              // Position along the axis, 0 to 1
    double x;                // Value of the axis
    int valid;               // False if the label could not be evaluated, or has a different form from the others
    char *label;             // The label
    int Ntok;                // The number of tokens in the label
    int type[MAX_TOKENS];    // The type of each token
    int decimals[MAX_TOKENS]; // The number of decimal places in each numerical token
    double value[MAX_TOKENS]; // The value of each token: a number, the number of a month or weekday, or a hash of text
} StepSample;

// Information about how one token changes along the axis
typedef struct {
    int varies;       // Flag indicating whether the token changes at all
    int dir;          // +1 if the value of the token increases along the axis, or -1 if it decreases
    int cyclic;       // 0: does not repeat; 1: regular cycle; 2: cycle of varying length
    double throw;     // The spread of values taken
    double cmin;      // The value (times dir) at which each cycle starts
    double period;    // The length of the cycle
    double offset;    // Ticks are placed at multiples of the tick interval from this value (times dir)
    double resolution; // The smallest amount by which the token changes, or 0 if it has many decimal places
} TokenInfo;

// A scheme for placing ticks
typedef struct {
    int token;       // The token whose changes are marked
    double interval; // The interval between ticks, in units of the token's value
    int preference;  // 0 for preferred schemes; 1 for those which mark changes of text or weekday
    int N;           // The number of ticks
    int *list;       // The ticks lie between samples list[i] and list[i]+1
    double minGap;   // The smallest gap between ticks, as a fraction of the length of the axis
} StepScheme;

// Everything needed to evaluate labels
typedef struct {
    EPSComm *x;
    pplset_axis *axis;
    pplObj *VarVal;     // The dummy variable of the format expression
    int splitDots;      // If true, dots separate numbers, as in 31.12.2012, and are not decimal points
} StepContext;

//! evalExpr - Evaluate an expression at a point on the axis. Errors are discarded.
//! \param [in] s - The context in which to evaluate labels
//! \param [in] expr - The expression
//! \param [in] x - The value on the axis
//! \param [out] number - The value of the expression, if it is a number, date or boolean
//! \param [out] string - The value of the expression, if it is a string, allocated with ppl_memAlloc(). Otherwise NULL.
//! \return Zero on success, or one if the expression could not be evaluated

static int evalExpr(const StepContext *s, pplExpr *expr, const double x, double *number, char **string) {
    ppl_context *c = s->x->c;
    const int stkLevelOld = c->stackPtr;
    int lOp, fail = 0;

    *number = GSL_NAN;
    *string = NULL;
    if (!gsl_finite(x)) return 1;
    s->VarVal->real = x;
    const pplObj *o = ppl_expEval(c, expr, &lOp, 1, s->x->iterDepth + 1);
    if ((o == NULL) || c->errStat.status) {
        ppl_tbClear(c);
        fail = 1;
    } else if (o->objType == PPLOBJ_STR) {
        *string = (char *) ppl_memAlloc(strlen((char *) o->auxil) + 1);
        if (*string == NULL) fail = 1;
        else strcpy(*string, (char *) o->auxil);
    } else if ((o->objType == PPLOBJ_NUM) || (o->objType == PPLOBJ_DATE) || (o->objType == PPLOBJ_BOOL)) {
        *number = o->real;
        fail = !gsl_finite(o->real);
    } else {
        fail = 1;
    }
    ppl_stackClean(c, stkLevelOld); // Discard anything left on the stack
    return fail;
}

//! matchName - Test whether a word is the name of a month or a day of the week, either in full, or abbreviated to three
//! letters
//! \param [in] c - The Pyxplot context
//! \param [in] in - The text, starting at the beginning of the word
//! \param [out] type - Set to TOK_MONTH or TOK_WEEKDAY if the word is recognised
//! \param [out] value - Set to the number of the month or weekday
//! \return The length of the name, or zero if the word is not recognised

static int matchName(const ppl_context *c, const char *in, int *type, double *value) {
    int best = 0, wordLen;
    for (wordLen = 0; isalpha((unsigned char) in[wordLen]); wordLen++);

    // Months are numbered from one, and weekdays from zero
    for (int i = 1; i <= 13 + 7; i++) {
        const int isMonth = (i <= 13);
        const char *name = isMonth ? ppl_getMonthName(c, i) : ppl_getWeekDayName(c, i - 14);
        const int len = strlen(name);
        int match = 0;
        if (name[0] == '?') continue;
        // Full names may be made up of more than one word
        if ((strncmp(in, name, len) == 0) && (!isalpha((unsigned char) in[len]))) match = len;
        else if ((wordLen == 3) && (len > 3) && (strncmp(in, name, 3) == 0)) match = 3;
        if (match > best) {
            best = match;
            *type = isMonth ? TOK_MONTH : TOK_WEEKDAY;
            *value = isMonth ? i : (i - 14);
        }
    }
    return best;
}

//! addToken - Add a token to the list of those found in a label
//! \param [in,out] out - The label
//! \param [in] type - The type of the token
//! \param [in] value - The value of the token
//! \param [in] decimals - The number of decimal places in the token

static void addToken(StepSample *out, const int type, const double value, const int decimals) {
    if (out->Ntok >= MAX_TOKENS) return;
    out->type[out->Ntok] = type;
    out->value[out->Ntok] = value;
    out->decimals[out->Ntok] = decimals;
    out->Ntok++;
}

//! tokenise - Split a label into tokens
//! \param [in] s - The context in which to evaluate labels
//! \param [in,out] out - The label. Its tokens are filled in.

static void tokenise(const StepContext *s, StepSample *out) {
    const char *in = out->label;
    int i = 0;
    out->Ntok = 0;

    while (in[i] != '\0') {
        // Any text before the next number is reduced to a hash, leaving out the names of months and weekdays
        double hash = 5381;
        int Nchars = 0;
        while ((in[i] != '\0') && (!isdigit((unsigned char) in[i]))) {
            const int wordStart = (i == 0) || (!isalpha((unsigned char) in[i - 1]));
            int type = 0, len = 0;
            double value = 0;
            if (wordStart && isalpha((unsigned char) in[i])) len = matchName(s->x->c, in + i, &type, &value);
            if (len > 0) {
                addToken(out, type, value, 0);
                i += len;
                continue;
            }
            // A sign only belongs to the number which follows it if it does not separate it from something before it
            if ((in[i] == '-') && isdigit((unsigned char) in[i + 1]) &&
                ((i == 0) || (!isalnum((unsigned char) in[i - 1]))))
                break;
            hash = fmod(hash * 33 + (unsigned char) in[i], 1e12);
            Nchars++;
            i++;
        }
        if (Nchars > 0) addToken(out, TOK_TEXT, hash, 0);
        if (in[i] == '\0') break;

        // Read a number
        const double sign = (in[i] == '-') ? -1 : 1;
        if (in[i] == '-') i++;
        double value = 0, place = 1;
        int decimals = 0;
        for (; isdigit((unsigned char) in[i]); i++) value = value * 10 + (in[i] - '0');
        if ((!s->splitDots) && (in[i] == '.') && isdigit((unsigned char) in[i + 1])) {
            for (i++; isdigit((unsigned char) in[i]); i++) {
                place /= 10;
                value += place * (in[i] - '0');
                decimals++;
            }
        }
        addToken(out, TOK_NUMBER, sign * value, decimals);
    }
}

//! findSplitDots - Look for numbers in a label which are separated by dots, which may not be decimal points, as in
//! 31.12.2012 or 09.45
//! \param [in] in - The label
//! \return 2 if the dots are not decimal points, 1 if they might not be, 0 if the label does not tell us, or -1 if they
//! are decimal points

static int findSplitDots(const char *in) {
    int result = 0;
    for (int i = 0; in[i] != '\0'; i++) {
        if ((!isdigit((unsigned char) in[i])) || ((i > 0) && isdigit((unsigned char) in[i - 1]))) continue;
        int j = i, dots = 0, dotPos = 0;
        for (; isdigit((unsigned char) in[j]) || ((in[j] == '.') && isdigit((unsigned char) in[j + 1])); j++)
            if (in[j] == '.') {
                dots++;
                dotPos = j;
            }
        if (dots > 1) return 2;
        if (dots == 1) {
            // If the dot separates components of a time or date, the second will not exceed 59
            if (in[dotPos + 1] >= '6') return -1;
            // A leading zero, as in 09.45, but not in 0.45
            if ((in[i] == '0') && (in[i + 1] != '.')) result = 1;
        }
        i = j - 1;
    }
    return result;
}

//! evalLabel - Evaluate the label at a point on the axis, and split it into tokens
//! \param [in] s - The context in which to evaluate labels
//! \param [in] pos - The position of the point along the axis
//! \param [in] x - The value of the axis at the point
//! \param [in] pattern - If not NULL, the label is invalid unless it has the same types of tokens as this one
//! \param [out] out - The label

static void evalLabel(const StepContext *s, const double pos, const double x, const StepSample *pattern,
                      StepSample *out) {
    double dummy;
    out->pos = pos;
    out->x = x;
    out->Ntok = 0;
    out->valid = (!evalExpr(s, (pplExpr *) s->axis->format, x, &dummy, &out->label)) && (out->label != NULL);
    if (!out->valid) return;
    tokenise(s, out);
    if ((pattern != NULL) && ((out->Ntok != pattern->Ntok) ||
                              (memcmp(out->type, pattern->type, pattern->Ntok * sizeof(int)) != 0)))
        out->valid = 0;
}

//! jitter - Return a pseudo-random number between 0 and 1, which is always the same for a given seed. Labels are sampled
//! at slightly irregular intervals, because sampling them evenly might miss changes which also occur at regular
//! intervals.
//! \param [in] i - The seed
//! \return A number between 0 and 1

static double jitter(const int i) {
    const double v = sin(i * 12.9898 + 4.1414) * 43758.5453;
    return v - floor(v);
}

//! probeValue - Return the value of a point beyond one of the ends of the axis, by extrapolating its range linearly
//! \param [in] axis - The axis
//! \param [in] i - The number of the point, from 0 to 2*N_PROBE-1. The first N_PROBE are beyond the lower end of the
//! axis, and the remainder are beyond the upper end. In each case, values increase with <i>.
//! \return The value

static double probeValue(const pplset_axis *axis, const int i) {
    const double a = pplaxis_InvGetPosition(0, axis), b = pplaxis_InvGetPosition(1, axis);
    const double min = ppl_min(a, b), range = fabs(b - a);
    if (i < N_PROBE) return min - 3 * range * (N_PROBE - i - jitter(i)) / N_PROBE;
    return min + range + 3 * range * (i - N_PROBE + jitter(i)) / N_PROBE;
}

//! classifyValue - Return the value of one of the points at which labels are sampled when testing whether they have steps.
//! The first and last points are fractionally beyond the ends of the axis, because the only steps may be at its ends. For
//! example, on an axis which spans exactly one month, the name of the month only changes at the ends.
//! \param [in] axis - The axis
//! \param [in] i - The number of the point, from -1 to N_CLASSIFY
//! \return The value

static double classifyValue(const pplset_axis *axis, const int i) {
    if ((i >= 0) && (i < N_CLASSIFY)) return pplaxis_InvGetPosition((i + jitter(i)) / N_CLASSIFY, axis);
    const double end = (i < 0) ? 0 : 1, inside = (i < 0) ? 1e-6 : (1 - 1e-6);
    return 2 * pplaxis_InvGetPosition(end, axis) - pplaxis_InvGetPosition(inside, axis);
}

//! hasSteps_number - Test whether a numerical argument of a format expression changes in discrete steps, or counts
//! through a repeating cycle
//! \param [in] s - The context in which to evaluate labels
//! \param [in] expr - The argument
//! \param [out] varies - Set to true if the argument varies along the axis
//! \param [out] trivial - Set to true if the argument is simply the value of the axis, rounded to an integer
//! \return True if the argument has steps

static int hasSteps_number(const StepContext *s, pplExpr *expr, int *varies, int *trivial) {
    double v[N_CLASSIFY + 2 * N_PROBE], xv[N_CLASSIFY + 2 * N_PROBE], min = 0, max = 0;
    int N = 0, Nconst = 0, Ntest = 0, NUp = 0, NDown = 0;
    char *str;
    const double range = fabs(pplaxis_InvGetPosition(1, s->axis) - pplaxis_InvGetPosition(0, s->axis));

    // Sample the argument along the axis, testing at each point whether it changes over a minute distance
    *varies = 0;
    *trivial = 1;
    for (int i = -1; i <= N_CLASSIFY; i++) {
        const double x = classifyValue(s->axis, i);
        double y, y2;
        if (evalExpr(s, expr, x, &y, &str)) continue;
        if (!evalExpr(s, expr, x + 1e-7 * range, &y2, &str)) {
            Ntest++;
            if (y == y2) Nconst++;
        }
        if ((N == 0) || (y < min)) min = y;
        if ((N == 0) || (y > max)) max = y;
        if (fabs(y - x) > 1) *trivial = 0;
        xv[N] = x;
        v[N++] = y;
    }
    *varies = (N > 0) && (max > min);
    if (!*varies) {
        *trivial = 0;
        return 0;
    }
    if ((Ntest > 0) && (Nconst >= 0.8 * Ntest)) return 1;
    *trivial = 0;

    // Arguments which vary continuously may nonetheless count through a cycle, as x%60 does. Sample beyond the ends of
    // the axis, in order to see more of any cycle.
    N = 0;
    for (int i = 0; i < 2 * N_PROBE + N_CLASSIFY; i++) {
        double x, y;
        if (i < N_PROBE) x = probeValue(s->axis, i);
        else if (i >= N_PROBE + N_CLASSIFY) x = probeValue(s->axis, i - N_CLASSIFY);
        else {
            const double p = (i - N_PROBE + jitter(i)) / N_CLASSIFY;
            const double a = pplaxis_InvGetPosition(0, s->axis), b = pplaxis_InvGetPosition(1, s->axis);
            x = ppl_min(a, b) + range * p;
        }
        if (evalExpr(s, expr, x, &y, &str)) continue;
        if ((N == 0) || (y < min)) min = y;
        if ((N == 0) || (y > max)) max = y;
        if (N > 0) {
            if (y > v[N - 1]) NUp++;
            if (y < v[N - 1]) NDown++;
        }
        xv[N] = x;
        v[N++] = y;
    }
    const int dir = (NUp >= NDown) ? 1 : -1;
    const double throw = max - min;
    int Nreset = 0, Ngood = 0;
    for (int i = 1; (i < N) && (Nreset < MAX_RESETS); i++) {
        if ((v[i - 1] - v[i]) * dir < 0.4 * throw) continue;
        // Bisect to find out whether the value really jumps, from one end of its range to the other
        double x0 = xv[i - 1], x1 = xv[i], v0 = v[i - 1], v1 = v[i];
        for (int j = 0; j < 80; j++) {
            const double xm = (x0 + x1) / 2;
            double vm;
            if ((xm == x0) || (xm == x1) || evalExpr(s, expr, xm, &vm, &str)) break;
            if (fabs(vm - v0) < fabs(vm - v1)) {
                x0 = xm;
                v0 = vm;
            } else {
                x1 = xm;
                v1 = vm;
            }
        }
        const double jump = (v0 - v1) * dir;
        Nreset++;
        if ((jump > 0.9 * throw) && (jump < 1.1 * throw)) Ngood++;
    }
    return (Ngood >= 1) && (Ngood >= 0.75 * Nreset);
}

//! hasSteps_string - Test whether a string, which is either a label or an argument of a format expression, changes in
//! discrete steps
//! \param [in] s - The context in which to evaluate labels
//! \param [in] expr - The expression which yields the string
//! \param [out] varies - Set to true if the string varies along the axis
//! \param [out] trivial - Set to true if the string is simply the value of the axis, rounded to an integer
//! \return True if the string has steps

static int hasSteps_string(const StepContext *s, pplExpr *expr, int *varies, int *trivial) {
    StepSample first, now;
    int Nvalid = 0, Nconst = 0, Ntest = 0;
    int tokVaries[MAX_TOKENS] = {0}, tokDecimal[MAX_TOKENS] = {0};
    const double range = fabs(pplaxis_InvGetPosition(1, s->axis) - pplaxis_InvGetPosition(0, s->axis));

    *varies = 0;
    *trivial = 1;
    first.Ntok = 0;
    for (int i = -1; i <= N_CLASSIFY; i++) {
        const double x = classifyValue(s->axis, i);
        double dummy;
        char *str2;
        if (evalExpr(s, expr, x, &dummy, &now.label) || (now.label == NULL)) continue;
        if (!evalExpr(s, expr, x + 1e-7 * range, &dummy, &str2) && (str2 != NULL)) {
            Ntest++;
            if (strcmp(str2, now.label) == 0) Nconst++;
        }
        tokenise(s, &now);
        if (Nvalid++ == 0) first = now;
        if (strcmp(now.label, first.label) != 0) *varies = 1;
        if (now.Ntok != first.Ntok) continue;
        for (int j = 0; j < now.Ntok; j++) {
            if (now.decimals[j] > 0) tokDecimal[j] = 1;
            if (now.value[j] != first.value[j]) {
                tokVaries[j] = 1;
                if (fabs(now.value[j] - x) > 1) *trivial = 0;
            }
        }
    }

    // The string has steps if it is usually constant over short distances, and something other than a decimal varies
    int result = 0, Nvary = 0;
    for (int j = 0; j < first.Ntok; j++)
        if (tokVaries[j]) {
            Nvary++;
            if (!tokDecimal[j]) result = 1;
            if (first.type[j] != TOK_NUMBER) *trivial = 0;
        }
    if (Nvary != 1) *trivial = 0;
    return result && (Nconst >= 0.8 * Ntest);
}

//! findSteps - Decide whether the labels along an axis change in discrete steps
//! \param [in] s - The context in which to evaluate labels
//! \return One of the TICKSTEPS_* constants, where TICKSTEPS_DONE indicates that the labels have discrete steps

static int findSteps(const StepContext *s) {
    ppl_context *c = s->x->c;
    const char *format = ((pplExpr *) s->axis->format)->ascii;
    int start, NArgs, close, CommaPositions[MAX_ARGS + 2], steps = 0, Nvary = 0, trivialAll = 1, parsed = 0;

    // If the format expression has the form "string"%(arguments), look at each of the arguments
    if (!eps_plot_ticking_parseFormat(format, &start, CommaPositions, &NArgs, &close, MAX_ARGS)) {
        int i = start + close + 1;
        for (; (format[i] != '\0') && isspace((unsigned char) format[i]); i++);
        parsed = (format[i] == '\0');
        for (i = 0; parsed && (i < NArgs); i++) {
            pplExpr *expr = NULL;
            char msg[PPL_MSG_LENGTH], *str;
            int end = 0, ep = 0, es = 0, varies = 0, trivial = 0;
            double number;
            ppl_expCompile(c, 0, 0, "", format + start + CommaPositions[i] + 1, &end, 0, 0, 0, &expr, &ep, &es, msg);
            if (es || c->errStat.status || (expr == NULL)) {
                ppl_tbClear(c);
                if (expr != NULL) pplExpr_free(expr);
                parsed = 0;
                break;
            }
            // Find out whether the argument is a string or a number
            str = NULL;
            for (int j = 0; j < 16; j++)
                if (!evalExpr(s, expr, pplaxis_InvGetPosition((j + 0.5) / 16, s->axis), &number, &str)) break;
            if ((str != NULL) ? hasSteps_string(s, expr, &varies, &trivial) :
                                hasSteps_number(s, expr, &varies, &trivial))
                steps = 1;
            pplExpr_free(expr);
            if (varies) Nvary++;
            if (varies && !trivial) trivialAll = 0;
        }
    }
    // Otherwise, we can only look at the whole label
    if (!parsed) {
        int varies, trivial;
        steps = hasSteps_string(s, (pplExpr *) s->axis->format, &varies, &trivial);
        Nvary = varies ? 1 : 0;
        trivialAll = trivial;
    }

    if (!steps) return TICKSTEPS_CONT;
    // If the label is simply the axis's value, rounded to an integer, then evenly spaced ticks are best
    if ((Nvary == 1) && trivialAll) return TICKSTEPS_FAILED;
    return TICKSTEPS_DONE;
}

//! sampleValue - Return the value of the axis at a point between two samples
//! \param [in] s - The context in which to evaluate labels
//! \param [in] a - The first sample
//! \param [in] b - The second sample
//! \param [in] t - The position of the point between them, 0 to 1
//! \return The value of the axis

static double sampleValue(const StepContext *s, const StepSample *a, const StepSample *b, const double t) {
    if (t <= 0) return a->x;
    if (t >= 1) return b->x;
    // Samples which are beyond the ends of the axis have the same position as the end
    if ((a->pos == b->pos) || (a->pos < 0) || (b->pos > 1)) return a->x + (b->x - a->x) * t;
    return pplaxis_InvGetPosition(a->pos + (b->pos - a->pos) * t, s->axis);
}

//! isReset - Test whether a token's value returns to the start of its cycle between two points
//! \param [in] t - Information about the token
//! \param [in] w0 - The value of the token (times dir) at the first point
//! \param [in] w1 - The value of the token (times dir) at the second point
//! \return True if the token has returned to the start of its cycle

static int isReset(const TokenInfo *t, const double w0, const double w1) {
    return t->cyclic && ((w0 - w1) > 0.4 * t->period);
}

//! isStep - Test whether there should be a tick between two points
//! \param [in] t - Information about the token whose changes are being marked
//! \param [in] type - The type of the token
//! \param [in] m - The interval between ticks
//! \param [in] v0 - The value of the token at the first point
//! \param [in] v1 - The value of the token at the second point, which has a greater value on the axis
//! \return True if there should be a tick

static int isStep(const TokenInfo *t, const int type, const double m, const double v0, const double v1) {
    if (v0 == v1) return 0;
    if (type == TOK_TEXT) return 1;
    const double w0 = v0 * t->dir, w1 = v1 * t->dir, eps = 1e-9;
    const int reset = isReset(t, w0, w1);

    // Regular cycles are divided into equal parts
    if ((t->cyclic == 1) && (reset || (w1 > w0))) {
        double u0 = fmod(w0 - t->offset, t->period), u1 = fmod(w1 - t->offset, t->period);
        if (u0 < 0) u0 += t->period;
        if (u1 < 0) u1 += t->period;
        if (u1 < u0 - 0.4 * t->period) return 1;
        return floor(u0 / m + eps) != floor(u1 / m + eps);
    }

    // In cycles of varying length, there is always a tick at the start of the cycle. Leave out ticks which are close to
    // the end of the cycle, so that they are not too close to it.
    if (reset) return 1;
    if ((t->cyclic == 2) && (m > t->resolution) && (w1 - t->cmin >= t->period - 0.51 * m)) return 0;

    // Moving forwards, mark each multiple of m as it is reached. Moving backwards, mark it as it is passed.
    if (w1 > w0) return floor((w1 - t->offset) / m + eps) > floor((w0 - t->offset) / m + eps);
    return ceil((w1 - t->offset) / m - eps) < ceil((w0 - t->offset) / m - eps);
}

//! analyseToken - Work out how a token changes along the axis, and whether it counts through a cycle
//! \param [in] s - The context in which to evaluate labels
//! \param [in] tok - The number of the token
//! \param [in] smp - The labels sampled along the axis
//! \param [in] Nsmp - The number of labels sampled along the axis
//! \param [in] probe - Labels sampled beyond the ends of the axis
//! \param [in] pattern - A label which has the usual types of tokens
//! \param [out] t - Information about the token

static void analyseToken(const StepContext *s, const int tok, const StepSample *smp, const int Nsmp,
                         const StepSample *probe, const StepSample *pattern, TokenInfo *t) {
    double min = 0, max = 0;
    int first = 1, Nup = 0, Ndown = 0, decimals = 0;

    t->varies = 0;
    t->dir = 1;
    t->cyclic = 0;
    t->cmin = t->offset = t->period = t->throw = 0;
    t->resolution = 1;

    // Find the range of values taken, and the direction in which they change
    for (int i = 0; i < Nsmp; i++) {
        if (!smp[i].valid) continue;
        const double v = smp[i].value[tok];
        if (first || (v < min)) min = v;
        if (first || (v > max)) max = v;
        if (smp[i].decimals[tok] > decimals) decimals = smp[i].decimals[tok];
        first = 0;
        if ((i == 0) || (!smp[i - 1].valid)) continue;
        const double diff = (v - smp[i - 1].value[tok]) * ((smp[i].x >= smp[i - 1].x) ? 1 : -1);
        if (diff > 0) Nup++;
        if (diff < 0) Ndown++;
    }
    t->varies = (max > min);
    t->resolution = (decimals > 6) ? 0 : pow(10, -decimals);
    t->throw = max - min;
    if ((!t->varies) || (pattern->type[tok] == TOK_TEXT)) return;

    // Include the points beyond the ends of the axis, which may reveal a cycle which is not obvious within the axis
    for (int i = 0; i < 2 * N_PROBE; i++) {
        if (!probe[i].valid) continue;
        const double v = probe[i].value[tok];
        if (v < min) min = v;
        if (v > max) max = v;
        if ((i == 0) || (i == N_PROBE) || (!probe[i - 1].valid)) continue;
        if (v > probe[i - 1].value[tok]) Nup++;
        if (v < probe[i - 1].value[tok]) Ndown++;
    }
    t->dir = (Nup >= Ndown) ? 1 : -1;

    // Look for places where the value jumps back to the start of its range
    double before[MAX_RESETS], after[MAX_RESETS];
    int Nreset = 0, Nexamined = 0, othersChange = 0;
    for (int i = 1; (i < Nsmp + 2 * N_PROBE) && (Nexamined < MAX_RESETS); i++) {
        if ((i == Nsmp) || (i == Nsmp + N_PROBE)) continue;
        const StepSample *a = (i < Nsmp) ? &smp[i - 1] : &probe[i - 1 - Nsmp];
        const StepSample *b = (i < Nsmp) ? &smp[i] : &probe[i - Nsmp];
        if ((!a->valid) || (!b->valid)) continue;
        if (a->x > b->x) {
            const StepSample *swap = a;
            a = b;
            b = swap;
        }
        if ((a->value[tok] - b->value[tok]) * t->dir <= 0.4 * (max - min)) continue;

        // Bisect to find the values immediately before and after the jump
        StepSample lo = *a, hi = *b, mid;
        Nexamined++;
        for (int j = 0; j < 80; j++) {
            const double x = (lo.x + hi.x) / 2;
            if ((x == lo.x) || (x == hi.x)) break;
            evalLabel(s, 0, x, pattern, &mid);
            if (!mid.valid) break;
            if (fabs(mid.value[tok] - lo.value[tok]) < fabs(mid.value[tok] - hi.value[tok])) lo = mid;
            else hi = mid;
        }
        if ((lo.value[tok] - hi.value[tok]) * t->dir <= 0.4 * (max - min)) continue; // Changes smoothly after all
        before[Nreset] = lo.value[tok] * t->dir;
        after[Nreset] = hi.value[tok] * t->dir;
        Nreset++;
        // See whether the start of the cycle coincides with a change in some larger unit. Finer units will also start
        // their cycles at this point, so ignore numbers which have decreased.
        for (int j = 0; j < pattern->Ntok; j++)
            if ((j != tok) && (lo.value[j] != hi.value[j]) &&
                ((pattern->type[j] != TOK_NUMBER) || ((hi.value[j] - lo.value[j]) * t->dir > 0)))
                othersChange = 1;
    }
    if ((Nreset == 0) || (Nreset < 0.75 * Nexamined)) return;

    // Find the most common start and end points of the cycle
    int best = 0, bestCount = 0;
    double longest = before[0], earliest = after[0];
    for (int i = 0; i < Nreset; i++) {
        int count = 0;
        for (int j = 0; j < Nreset; j++)
            if ((fabs(before[i] - before[j]) < 1e-3 * (max - min)) && (fabs(after[i] - after[j]) < 1e-3 * (max - min)))
                count++;
        if (count > bestCount) {
            best = i;
            bestCount = count;
        }
        if (before[i] > longest) longest = before[i];
        if (after[i] < earliest) earliest = after[i];
    }
    // Cycles which count from 1 to somewhere between 28 and 31 are days of the month. We may have seen too few months to
    // discover that their lengths vary.
    const int daysOfMonth = (pattern->type[tok] == TOK_NUMBER) && (decimals == 0) && (earliest == 1) &&
            (longest >= 28) && (longest <= 31);
    if ((bestCount >= 2) && (bestCount >= 0.75 * Nreset) && (!daysOfMonth)) {
        t->cyclic = 1;
        t->cmin = after[best];
        t->period = before[best] - after[best] + ((decimals > 3) ? 0 : t->resolution);
        if (fabs(t->period - floor(t->period + 0.5)) < 2e-3 * t->period) t->period = floor(t->period + 0.5);
        if (fabs(t->cmin - floor(t->cmin + 0.5)) < 1e-3 * t->period) t->cmin = floor(t->cmin + 0.5);
        // Cycles such as the months of the year start from one, and so quarters start in months 1, 4, 7 and 10. But in
        // the cycle of hours on a 12-hour clock, which also start from one, hours 3, 6, 9 and 12 should be marked. They
        // can be told apart because nothing else changes when the hour passes from 12 to 1.
        t->offset = t->cmin;
        if ((pattern->type[tok] == TOK_NUMBER) && ((t->dir < 0) || (!othersChange))) t->offset = 0;
    } else {
        t->cyclic = 2;
        t->cmin = earliest;
        t->period = longest - earliest + t->resolution;
        t->offset = 0;
    }
}

//! addScheme - Add a scheme for placing ticks to the list, if it yields any ticks
//! \param [in,out] list - The list of schemes
//! \param [in,out] N - The number of schemes in the list
//! \param [in] tok - The number of the token whose changes are marked
//! \param [in] t - Information about the token
//! \param [in] type - The type of the token
//! \param [in] m - The interval between ticks. For text tokens, mark one in every <m> changes.
//! \param [in] smp - The labels sampled along the axis
//! \param [in] Nsmp - The number of labels sampled along the axis
//! \param [in] allowDense - If true, allow ticks which are so closely spaced that some may have been missed

static void addScheme(StepScheme *list, int *N, const int tok, const TokenInfo *t, const int type, const double m,
                      const StepSample *smp, const int Nsmp, const int allowDense) {
    if (*N >= MAX_SCHEMES) return;
    StepScheme *out = &list[*N];
    TokenInfo info = *t;
    int count = 0, changes = 0;
    // When marking every second day of the month, count from the start of the month
    if ((t->cyclic == 2) && (m < 5)) info.offset = t->cmin;

    // Two passes: count the ticks, and then store them
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1) {
            if ((count == 0) || ((!allowDense) && (count > Nsmp / 6))) return;
            out->list = (int *) ppl_memAlloc(count * sizeof(int));
            if (out->list == NULL) return;
        }
        count = changes = 0;
        for (int i = 0; i < Nsmp - 1; i++) {
            if ((!smp[i].valid) || (!smp[i + 1].valid)) continue;
            const int fwd = smp[i + 1].x >= smp[i].x;
            const double v0 = smp[fwd ? i : (i + 1)].value[tok], v1 = smp[fwd ? (i + 1) : i].value[tok];
            if (!isStep(&info, type, m, v0, v1)) continue;
            if ((type == TOK_TEXT) && ((changes++) % (int) m != 0)) continue;
            if (pass == 1) out->list[count] = i;
            count++;
        }
    }
    out->token = tok;
    out->interval = m;
    out->preference = (type == TOK_TEXT) || (type == TOK_WEEKDAY);
    out->N = count;
    out->minGap = 1;
    for (int i = 1; i < count; i++) {
        const double gap = smp[out->list[i]].pos - smp[out->list[i - 1]].pos;
        if (gap < out->minGap) out->minGap = gap;
    }
    (*N)++;
}

//! addSchemesForToken - Add all the sensible ways of marking a token's changes to the list of schemes
//! \param [in,out] list - The list of schemes
//! \param [in,out] N - The number of schemes in the list
//! \param [in] tok - The number of the token
//! \param [in] t - Information about the token
//! \param [in] type - The type of the token
//! \param [in] smp - The labels sampled along the axis
//! \param [in] Nsmp - The number of labels sampled along the axis
//! \param [in] allowDense - If true, allow ticks which are so closely spaced that some may have been missed

static void addSchemesForToken(StepScheme *list, int *N, const int tok, const TokenInfo *t, const int type,
                               const StepSample *smp, const int Nsmp, const int allowDense) {
    // Text has no natural sequence, so mark every change, or every nth change
    if (type == TOK_TEXT) {
        const int every[] = {1, 2, 5, 10, 20, 50, 100, 0};
        for (int i = 0; every[i] > 0; i++) addScheme(list, N, tok, t, type, every[i], smp, Nsmp, allowDense);
        return;
    }

    // Regular cycles: consider each factor of the cycle's length
    const int period = (int) ppl_min(t->period, 1e5);
    const int integral = (t->cyclic == 1) && (fabs(t->period - period) < 1e-6);
    if (integral) {
        for (int m = 1; m <= period; m++) {
            if (period % m != 0) continue;
            // Divide decimal cycles only into parts which people find natural: 15 minutes, but not 12 minutes; and 25
            // degrees, but not 40
            if ((period % 5 == 0) && (m > 2) && (m % 5 != 0)) continue;
            if ((period % 100 == 0) && (period % 9 != 0) && (m < period)) {
                int mantissa = m;
                while (mantissa % 10 == 0) mantissa /= 10;
                if ((mantissa != 1) && (mantissa != 2) && (mantissa != 5) && (mantissa != 25)) continue;
            }
            if (m >= t->resolution) addScheme(list, N, tok, t, type, m, smp, Nsmp, allowDense);
        }
    } else if (t->cyclic) {
        // The start of each cycle
        addScheme(list, N, tok, t, type, t->period, smp, Nsmp, allowDense);
        // Every 15 days
        if ((t->cyclic == 2) && (t->period > 25) && (t->period < 35))
            addScheme(list, N, tok, t, type, 15, smp, Nsmp, allowDense);
    }

    // Other numbers: consider multiples of 1, 2 and 5 times powers of ten
    const double largest = t->cyclic ? (t->period / 1.9) : (10 * t->throw);
    const double smallest = ppl_max(t->resolution, 1e-5 * t->throw);
    for (int k = (int) floor(log10(smallest)); k <= (int) ceil(log10(largest)); k++) {
        const int mantissas[] = {1, 2, 5};
        if (integral && (k >= 0)) break; // These have been added above
        for (int j = 0; j < 3; j++) {
            const double m = mantissas[j] * pow(10, k);
            if ((m < smallest * 0.999) || (m > largest)) continue;
            if ((t->cyclic == 1) && (!integral) && (fabs(t->period / m - floor(t->period / m + 0.5)) > 1e-6)) continue;
            addScheme(list, N, tok, t, type, m, smp, Nsmp, allowDense);
        }
    }
}

//! findPlateauEnd - Find the point, beyond a given point, at which a token's value next changes
//! \param [in] s - The context in which to evaluate labels
//! \param [in] tok - The number of the token
//! \param [in] pattern - A label which has the usual types of tokens
//! \param [in] from - The label at the starting point
//! \param [in] far - The maximum distance to look beyond the starting point
//! \param [out] out - The label immediately after the change
//! \return True if a change was found

static int findPlateauEnd(const StepContext *s, const int tok, const StepSample *pattern, const StepSample *from,
                          const double far, StepSample *out) {
    StepSample lo = *from, hi, mid;
    evalLabel(s, 0, from->x + far, pattern, &hi);
    if ((!hi.valid) || (hi.value[tok] == from->value[tok])) return 0;
    for (int i = 0; i < 100; i++) {
        const double x = (lo.x + hi.x) / 2;
        if ((x == lo.x) || (x == hi.x)) break;
        evalLabel(s, 0, x, pattern, &mid);
        if (!mid.valid) return 0;
        if (mid.value[tok] == from->value[tok]) lo = mid;
        else hi = mid;
    }
    *out = hi;
    return 1;
}

//! locateStep - Find the precise point at which a step occurs
//! \param [in] s - The context in which to evaluate labels
//! \param [in] a - The sample before the step
//! \param [in] b - The sample after the step
//! \param [in] pattern - A label which has the usual types of tokens
//! \param [in] t - Information about the token whose changes are marked
//! \param [in] scheme - The scheme which marks this step
//! \param [out] out - The label immediately after the step, and its position

static void locateStep(const StepContext *s, const StepSample *a, const StepSample *b, const StepSample *pattern,
                       const TokenInfo *t, const StepScheme *scheme, StepSample *out) {
    // The step is approached from the side which has lower values on the axis, as it is the label on the side with
    // higher values that should be displayed
    const int tok = scheme->token, type = pattern->type[tok], fwd = (b->x >= a->x);
    TokenInfo info = *t;
    if ((t->cyclic == 2) && (scheme->interval < 5)) info.offset = t->cmin;
    double tLo = fwd ? 0 : 1, tHi = fwd ? 1 : 0;
    StepSample lo = fwd ? *a : *b, hi = fwd ? *b : *a, mid;

    for (int i = 0; i < 100; i++) {
        const double tm = (tLo + tHi) / 2;
        const double x = sampleValue(s, a, b, tm);
        if ((tm == tLo) || (tm == tHi) || (x == lo.x) || (x == hi.x)) break;
        evalLabel(s, 0, x, pattern, &mid);
        if (!mid.valid) break;
        if (isStep(&info, type, scheme->interval, lo.value[tok], mid.value[tok])) {
            hi = mid;
            tHi = tm;
        } else {
            lo = mid;
            tLo = tm;
        }
    }

    // Rounding may mean that the label takes some other value for a minute distance before settling on its new value. For
    // example, x%360 may be rounded to 360 immediately before it returns to zero.
    const double xOld = hi.x, range = fabs(pplaxis_InvGetPosition(1, s->axis) - pplaxis_InvGetPosition(0, s->axis));
    StepSample next;
    if (findPlateauEnd(s, tok, pattern, &hi, 1e-8 * range, &next)) hi = next;

    // If the label shows decimal places, then its value is rounded to the nearest decimal, and not rounded down. The
    // tick belongs in the middle of the region where the rounded value is shown, unless a new cycle starts within it.
    else if ((pattern->type[tok] == TOK_NUMBER) && (t->resolution > 0) && (t->resolution < 1) &&
             (!isReset(t, lo.value[tok] * t->dir, hi.value[tok] * t->dir))) {
        for (double far = 1e-7 * range; far < 0.05 * range; far *= 1.5) {
            if (!findPlateauEnd(s, tok, pattern, &hi, far, &next)) continue;
            if (isReset(t, hi.value[tok] * t->dir, next.value[tok] * t->dir)) {
                hi = next;
            } else {
                evalLabel(s, 0, (hi.x + next.x) / 2, pattern, &mid);
                if (mid.valid && (strcmp(mid.label, hi.label) == 0)) hi = mid;
            }
            break;
        }
    }

    // If there is an integer which is equal to this value, to within numerical accuracy, use that instead
    const double rounded = floor(hi.x + 0.5);
    if ((rounded != hi.x) && (fabs(rounded - hi.x) <= 1e-10 * ppl_max(fabs(hi.x), fabs(b->x - a->x)))) {
        evalLabel(s, 0, rounded, pattern, &mid);
        if (mid.valid && (strcmp(mid.label, hi.label) == 0)) hi = mid;
    }
    *out = hi;
    out->pos = a->pos + (b->pos - a->pos) * tHi;
    if ((hi.x != xOld) && (s->axis->AxisLinearInterpolation == NULL)) out->pos = pplaxis_GetPosition(hi.x, s->axis, 0, 1);
    out->pos = ppl_max(0, ppl_min(1, out->pos));
}

//! labelExtent - Estimate the distance along the axis which must be left between labels so that they do not overlap
//! \param [in] s - The context in which to evaluate labels
//! \param [in] smp - The labels sampled along the axis
//! \param [in] Nsmp - The number of labels sampled along the axis
//! \param [in] spacing - The normal spacing of ticks along this axis, which depends on its direction (metres)
//! \return The estimated distance (metres)

static double labelExtent(const StepContext *s, const StepSample *smp, const int Nsmp, const double spacing) {
    double longest = 0;
    const double fontSize = s->x->current->settings.FontSize;
    for (int i = 0; i < Nsmp; i += 7) {
        double len = 0;
        if (!smp[i].valid) continue;
        // Count the characters in the label, leaving out LaTeX commands
        for (const char *p = smp[i].label; *p != '\0'; p++) {
            if (*p == '\\') {
                while (isalpha((unsigned char) p[1])) p++;
                len += 0.5;
            } else if ((strchr("{}$^_", *p) == NULL) && ((*p & 0xC0) != 0x80)) {
                len += (strchr(" .,:;'il", *p) != NULL) ? 0.6 : 1;
            }
        }
        if (len > longest) longest = len;
    }
    const double width = (longest * 5.3 + 6) * fontSize / 72 * 0.0254, height = 12 * fontSize / 72 * 0.0254;

    // Work out the angle between the text and the axis. The normal spacing between ticks is 15mm on vertical axes, and
    // 25mm on horizontal ones (see eps_plot.c).
    const double bearing = asin(ppl_max(0, ppl_min(1, (spacing - 0.015) / 0.01)));
    double text = M_PI / 2;
    if (s->axis->TickLabelRotation == SW_TICLABDIR_VERT) text = 0;
    else if (s->axis->TickLabelRotation == SW_TICLABDIR_ROT) text = M_PI / 2 - s->axis->TickLabelRotate;
    const double angle = fabs(text - bearing);
    const double alongText = width / ppl_max(1e-3, fabs(cos(angle)));
    const double acrossText = height / ppl_max(1e-3, fabs(sin(angle)));
    return ppl_min(alongText, acrossText);
}

//! addThinnedSchemes - If there is no scheme which allows at least two labels to fit along the axis, then add some which
//! mark only some of the steps in the existing schemes. These place ticks at less natural positions, such as the start
//! of the months of April and June, but it is better that than to have only one label.
//! \param [in,out] list - The list of schemes
//! \param [in,out] N - The number of schemes in the list
//! \param [in] smp - The labels sampled along the axis
//! \param [in] gap - The minimum gap between labels, as a fraction of the length of the axis

static void addThinnedSchemes(StepScheme *list, int *N, const StepSample *smp, const double gap) {
    const int Nold = *N;
    for (int i = 0; i < Nold; i++)
        if ((list[i].N >= 2) && (list[i].minGap >= gap)) return;
    for (int i = 0; i < Nold; i++) {
        // Mark every nth step, where n is the smallest number which leaves enough space between labels
        for (int n = 2; (n < list[i].N) && (*N < MAX_SCHEMES); n++) {
            StepScheme new = list[i];
            new.N = (list[i].N - 1) / n + 1;
            new.minGap = 1;
            new.list = (int *) ppl_memAlloc(new.N * sizeof(int));
            if (new.list == NULL) return;
            for (int j = 0; j < new.N; j++) {
                new.list[j] = list[i].list[j * n];
                if (j > 0) new.minGap = ppl_min(new.minGap, smp[new.list[j]].pos - smp[new.list[j - 1]].pos);
            }
            if (new.minGap < gap) continue;
            list[(*N)++] = new;
            break;
        }
    }
}

//! addSkippedSchemes - Allow for places where the sequence of labels skips some values, as happened in Britain when 2nd
//! September 1752 was followed by 14th September. In a scheme which marks every tenth day, a tick is placed on the 14th,
//! because the 10th never happened. This may be too close to one of its neighbors, but it is better to leave it out than
//! to reject the whole scheme.
//! \param [in,out] list - The list of schemes
//! \param [in,out] N - The number of schemes in the list
//! \param [in] tokens - Information about each token
//! \param [in] pattern - A label which has the usual types of tokens
//! \param [in] smp - The labels sampled along the axis
//! \param [in] gap - The minimum gap between labels, as a fraction of the length of the axis

static void addSkippedSchemes(StepScheme *list, int *N, const TokenInfo *tokens, const StepSample *pattern,
                              const StepSample *smp, const double gap) {
    const int Nold = *N;
    for (int i = 0; (i < Nold) && (*N < MAX_SCHEMES); i++) {
        const int tok = list[i].token;
        const TokenInfo *t = &tokens[tok];
        if ((list[i].minGap >= gap) || (pattern->type[tok] != TOK_NUMBER)) continue;
        StepScheme new = list[i];
        new.N = 0;
        new.minGap = 1;
        new.list = (int *) ppl_memAlloc(list[i].N * sizeof(int));
        if (new.list == NULL) return;
        for (int j = 0; j < list[i].N; j++) {
            const int k = list[i].list[j];
            const double w0 = smp[k].value[tok] * t->dir, w1 = smp[k + 1].value[tok] * t->dir;
            const int skipped = (!isReset(t, w0, w1)) &&
                    (fabs(w1 - w0) > ppl_max(0.5 * list[i].interval, 1.5 * t->resolution));
            const int tooClose = ((j > 0) && (smp[k].pos - smp[list[i].list[j - 1]].pos < gap)) ||
                    ((j < list[i].N - 1) && (smp[list[i].list[j + 1]].pos - smp[k].pos < gap));
            if (skipped && tooClose) continue;
            if (new.N > 0) new.minGap = ppl_min(new.minGap, smp[k].pos - smp[new.list[new.N - 1]].pos);
            new.list[new.N++] = k;
        }
        if ((new.N > 0) && (new.N < list[i].N) && (new.minGap >= gap)) list[(*N)++] = new;
    }
}

//! isSubset - Test whether all the ticks in one list are also in another. Both must be in ascending order.
//! \param [in] a - The list which may be a subset of the other
//! \param [in] Na - The number of ticks in <a>
//! \param [in] b - The other list
//! \param [in] Nb - The number of ticks in <b>
//! \return True if all the ticks in <a> are in <b>

static int isSubset(const int *a, const int Na, const int *b, const int Nb) {
    int j = 0;
    for (int i = 0; i < Na; i++) {
        while ((j < Nb) && (b[j] < a[i])) j++;
        if ((j >= Nb) || (b[j] != a[i])) return 0;
    }
    return 1;
}

//! fillGreedily - Choose ticks on an axis where steps are not evenly spaced, such as a logarithmic one. Start with the
//! scheme which has fewest ticks, and add ticks from successively finer schemes wherever there is room for them.
//! \param [in] schemes - The list of schemes
//! \param [in] Nschemes - The number of schemes
//! \param [in] smp - The labels sampled along the axis
//! \param [in] Nsmp - The number of labels sampled along the axis
//! \param [in] gap - The minimum gap between ticks, as a fraction of the length of the axis
//! \param [in,out] chosen - For each interval between samples, the number of the scheme which places a tick there, or
//! -1 if there is none. Any ticks which are already present are kept.

static void fillGreedily(const StepScheme *schemes, const int Nschemes, const StepSample *smp, const int Nsmp,
                         const double gap, int *chosen) {
    unsigned char used[MAX_SCHEMES] = {0};
    for (int n = 0; n < Nschemes; n++) {
        // Find the coarsest scheme which has not yet been used
        int best = -1;
        for (int i = 0; i < Nschemes; i++) {
            if (used[i]) continue;
            if ((best < 0) || (schemes[i].preference < schemes[best].preference) ||
                ((schemes[i].preference == schemes[best].preference) && (schemes[i].N < schemes[best].N)))
                best = i;
        }
        used[best] = 1;
        // Fit in each of its ticks, if there is room
        for (int i = 0; i < schemes[best].N; i++) {
            const int k = schemes[best].list[i];
            int room = 1;
            for (int j = k; room && (j >= 0) && (smp[k].pos - smp[j].pos < gap); j--) room = (chosen[j] < 0);
            for (int j = k; room && (j < Nsmp - 1) && (smp[j].pos - smp[k].pos < gap); j++) room = (chosen[j] < 0);
            if (room) chosen[k] = best;
        }
    }
}

//! ticksAtRoundNumbers - Place ticks on an axis whose labels are simply its values, rounded to a small number of decimal
//! places. Ticks are placed at the values which are displayed exactly, without rounding.
//! \param [in] s - The context in which to evaluate labels
//! \param [in] AutoTicks - Array of two flags indicating whether minor and major ticks are to be placed automatically
//! \param [in] OutContext - The ppl_memAlloc context in which to allocate the lists of ticks
//! \return Zero on success, or one if the labels are not rounded values, in which case the axis is not changed

static int ticksAtRoundNumbers(const StepContext *s, const unsigned char *AutoTicks, const int OutContext) {
    const double a = pplaxis_InvGetPosition(0, s->axis), b = pplaxis_InvGetPosition(1, s->axis);
    const double min = ppl_min(a, b), max = ppl_max(a, b);
    StepSample first, now;
    int varying = -1;

    // Check that labels contain a single number which changes, which is always close to the value of the axis
    evalLabel(s, 0, a, NULL, &first);
    if (!first.valid) return 1;
    for (int i = 0; i < N_CLASSIFY; i++) {
        const double pos = (i + jitter(i)) / N_CLASSIFY;
        evalLabel(s, pos, pplaxis_InvGetPosition(pos, s->axis), &first, &now);
        if (!now.valid) return 1;
        for (int j = 0; j < now.Ntok; j++) {
            if ((now.value[j] == first.value[j]) && (j != varying)) continue;
            if ((first.type[j] != TOK_NUMBER) || ((varying >= 0) && (varying != j))) return 1;
            if (now.decimals[j] != first.decimals[j]) return 1;
            if (fabs(now.value[j] - now.x) > pow(10, -now.decimals[j])) return 1;
            varying = j;
        }
    }
    if (varying < 0) return 1;

    // Values are displayed exactly if they are multiples of this. Give up if there are too many, or none at all.
    const double unit = pow(10, -first.decimals[varying]);
    const double lower = ceil(min / unit - 1e-6), upper = floor(max / unit + 1e-6);
    const double number = upper - lower + 1;
    if ((number < 1) || (number > s->axis->PhysicalLengthMajor + 2)) return 1;
    const int N = (int) number;
    double *positions = (double *) ppl_memAlloc_incontext((N + 1) * sizeof(double), OutContext);
    char **labels = (char **) ppl_memAlloc_incontext((N + 1) * sizeof(char *), OutContext);
    if ((positions == NULL) || (labels == NULL)) return 1;
    for (int i = 0; i < N; i++) {
        const double x = (lower + i) * unit;
        // Allow for rounding error in formats which always round downwards, such as %d
        evalLabel(s, 0, x + 1e-9 * unit, &first, &now);
        if (!now.valid) return 1;
        positions[i] = ppl_max(0, ppl_min(1, pplaxis_GetPosition(x, s->axis, 0, 1)));
        labels[i] = (char *) ppl_memAlloc_incontext(strlen(now.label) + 1, OutContext);
        if (labels[i] == NULL) return 1;
        strcpy(labels[i], now.label);
    }
    labels[N] = NULL;
    s->axis->TickListPositions = positions;
    s->axis->TickListStrings = labels;

    // Minor ticks would have to be placed at values which cannot be displayed
    if (AutoTicks[0]) s->axis->MTickListPositions = NULL;
    if (AutoTicks[0]) s->axis->MTickListStrings = NULL;
    return 0;
}

//! eps_plot_ticking_steps - Place ticks automatically on an axis whose format expression yields labels which change in
//! discrete steps, such as times and dates
//! \param [in] x - The state of the EPS/PS rendering process for the canvas currently being drawn
//! \param [in] axis - The axis, which must have a format expression
//! \param [in] AutoTicks - Array of two flags indicating whether minor and major ticks are to be placed automatically
//! \param [in] force - If true, place ticks where the labels change, even if they do not appear to have discrete steps
//! \return One of the TICKSTEPS_* constants. The axis is only changed if this is TICKSTEPS_DONE.

int eps_plot_ticking_steps(EPSComm *x, pplset_axis *axis, const unsigned char *AutoTicks, const int force) {
    ppl_context *c = x->c;
    char VarName[2] = {"xyzc"[axis->xyz], '\0'};
    pplObj DummyTemp;
    StepContext s = {x, axis, NULL, 0};
    int status = TICKSTEPS_FAILED;
    TokenInfo tokens[MAX_TOKENS];

    if (DEBUG) ppl_log(&c->errcontext, "Using eps_plot_ticking_steps()");

    // Make temporary rough workspace
    const int OutContext = ppl_memAlloc_GetMemContext();
    const int ContextRough = ppl_memAlloc_DescendIntoNewContext();

    // Look up the variable x/y/z in user space, and give it the units of the axis
    ppl_contextGetVarPointer(c, VarName, &s.VarVal, &DummyTemp);
    {
        const int refCount = s.VarVal->refCount, amMalloced = s.VarVal->amMalloced;
        *s.VarVal = axis->DataUnit;
        s.VarVal->refCount = refCount;
        s.VarVal->amMalloced = amMalloced;
        s.VarVal->flagComplex = 0;
        s.VarVal->imag = 0;
    }

    // The distances between ticks (metres), as set up in eps_plot.c
    const double length = axis->PhysicalLengthMinor * 0.004;
    const double spacing = length / axis->PhysicalLengthMajor;
    if (!(length > 0)) goto CLEANUP;

    // Find out whether dots separate numbers, and whether labels change in steps
    for (int i = 0, decimal = 0; (i < 60) && (!decimal); i++) {
        double dummy;
        char *label;
        if (!evalExpr(&s, (pplExpr *) axis->format, pplaxis_InvGetPosition((i + jitter(i)) / 60, axis), &dummy, &label) &&
            (label != NULL)) {
            const int dots = findSplitDots(label);
            decimal = (dots < 0);
            if (decimal) s.splitDots = 0;
            else if (dots > 0) s.splitDots = 1;
            if (dots > 1) break;
        }
    }
    if (force) {
        // Labels which are rounded numbers are best placed at the numbers themselves, not where the rounding changes
        if (!ticksAtRoundNumbers(&s, AutoTicks, OutContext)) {
            status = TICKSTEPS_DONE;
            goto CLEANUP;
        }
    } else if ((status = findSteps(&s)) != TICKSTEPS_DONE) {
        goto CLEANUP;
    }
    status = TICKSTEPS_FAILED;

    // Sample labels along the axis. The first and last samples are fractionally beyond the ends of the axis, so that
    // steps which occur exactly at the ends are found.
    const int Nsmp = 4 + (int) ppl_max(MIN_SAMPLES, ppl_min(MAX_SAMPLES, axis->PhysicalLengthMajor * 200));
    StepSample *smp = (StepSample *) ppl_memAlloc(Nsmp * sizeof(StepSample));
    StepSample *probe = (StepSample *) ppl_memAlloc(2 * N_PROBE * sizeof(StepSample));
    StepScheme *schemes = (StepScheme *) ppl_memAlloc(MAX_SCHEMES * sizeof(StepScheme));
    int *chosen[2] = {(int *) ppl_memAlloc(Nsmp * sizeof(int)), (int *) ppl_memAlloc(Nsmp * sizeof(int))};
    if ((smp == NULL) || (probe == NULL) || (schemes == NULL) || (chosen[0] == NULL) || (chosen[1] == NULL))
        goto CLEANUP;
    for (int i = 1; i < Nsmp - 1; i++) {
        const double pos = (i == 1) ? 0 : ((i == Nsmp - 2) ? 1 : ((i - 1.5 + 0.9 * jitter(i)) / (Nsmp - 3)));
        evalLabel(&s, pos, pplaxis_InvGetPosition(pos, axis), NULL, &smp[i]);
    }
    for (int i = 0; i < Nsmp; i += Nsmp - 1) {
        const double end = (i == 0) ? 0 : 1, inside = (i == 0) ? 1e-6 : (1 - 1e-6);
        const double xEnd = pplaxis_InvGetPosition(end, axis);
        evalLabel(&s, end, 2 * xEnd - pplaxis_InvGetPosition(inside, axis), NULL, &smp[i]);
    }

    // Find the most common form which the labels take, and ignore any which have a different form
    const StepSample *pattern = NULL;
    for (int n = 0, bestCount = 0; n < 40; n++) {
        const StepSample *test = &smp[1 + n * (Nsmp - 3) / 39];
        int count = 0;
        if (!test->valid) continue;
        for (int i = 0; i < Nsmp; i++)
            if (smp[i].valid && (smp[i].Ntok == test->Ntok) &&
                (memcmp(smp[i].type, test->type, test->Ntok * sizeof(int)) == 0))
                count++;
        if (count > bestCount) {
            bestCount = count;
            pattern = test;
        }
    }
    if (pattern == NULL) goto CLEANUP;
    for (int i = 0; i < Nsmp; i++)
        if (smp[i].valid && ((smp[i].Ntok != pattern->Ntok) ||
                             (memcmp(smp[i].type, pattern->type, pattern->Ntok * sizeof(int)) != 0)))
            smp[i].valid = 0;
    for (int i = 0; i < 2 * N_PROBE; i++) evalLabel(&s, 0, probeValue(axis, i), pattern, &probe[i]);

    // On logarithmic axes, and those linked via non-linear functions, the spacing of steps varies along the axis
    int uniform = 1;
    {
        const double a = pplaxis_InvGetPosition(0, axis), b = pplaxis_InvGetPosition(1, axis);
        for (int i = 1; i < 8; i++)
            if (fabs(pplaxis_InvGetPosition(i / 8., axis) - (a + (b - a) * i / 8.)) > 0.02 * fabs(b - a)) uniform = 0;
    }

    // Make a list of all the ways in which ticks might be placed
    int Nschemes = 0;
    for (int i = 0; i < pattern->Ntok; i++) {
        analyseToken(&s, i, smp, Nsmp, probe, pattern, &tokens[i]);
        if (DEBUG) {
            char msg[PPL_MSG_LENGTH];
            ppl_snprintfTrunc(msg, sizeof(msg), "Token %d: type %d; varies %d; cyclic %d; start %g; period %g.", i,
                              pattern->type[i], tokens[i].varies, tokens[i].cyclic, tokens[i].cmin, tokens[i].period);
            ppl_log(&c->errcontext, msg);
        }
        if (tokens[i].varies)
            addSchemesForToken(schemes, &Nschemes, i, &tokens[i], pattern->type[i], smp, Nsmp, !uniform);
    }
    if (Nschemes == 0) goto CLEANUP;

    // Work out how closely spaced major ticks can be, as a fraction of the length of the axis
    const double gapLabel = labelExtent(&s, smp, Nsmp, spacing) / length;
    const double gapMinor = TICK_GAP_MINOR / length;
    unsigned char rejected[MAX_SCHEMES] = {0};
    StepSample *ticks = NULL;
    int Nticks = 0, fallback = -1, major = -1;

    if (uniform) addSkippedSchemes(schemes, &Nschemes, tokens, pattern, smp, gapLabel);
    if (uniform) addThinnedSchemes(schemes, &Nschemes, smp, gapLabel);

    // Consider each scheme, starting with the best one
    for (int attempt = 0; uniform && (attempt <= Nschemes); attempt++) {
        // The preference is for schemes which place as many ticks as would be usual for an axis of this length. Failing
        // that, allow more ticks, so long as the labels do not overlap. We want at least two labels if possible.
        int best = -1;
        double bestScore = 0;
        for (int i = 0; i < Nschemes; i++) {
            if (rejected[i] || (schemes[i].minGap < gapLabel)) continue;
            const int sparse = (schemes[i].N <= axis->PhysicalLengthMajor + 1.5) &&
                    (schemes[i].minGap >= 0.4 * spacing / length);
            if ((!sparse) && (schemes[i].N > 2 * axis->PhysicalLengthMajor + 2)) continue;
            const double score = 1e6 * (schemes[i].N >= 2) + 1e5 * sparse + 1e4 * (schemes[i].preference == 0) +
                    (sparse ? schemes[i].N : -schemes[i].N);
            if ((best < 0) || (score > bestScore)) {
                best = i;
                bestScore = score;
            }
        }
        // If all the schemes give adjacent ticks the same label, use the best of them anyway
        const int lastResort = (best < 0);
        if (lastResort) best = fallback;
        if (best < 0) break;
        if (fallback < 0) fallback = best;

        // Find the precise position of each tick
        Nticks = schemes[best].N;
        ticks = (StepSample *) ppl_memAlloc(Nticks * sizeof(StepSample));
        if (ticks == NULL) goto CLEANUP;
        int repeats = 0;
        for (int i = 0; i < Nticks; i++) {
            const int k = schemes[best].list[i];
            locateStep(&s, &smp[k], &smp[k + 1], pattern, &tokens[schemes[best].token], &schemes[best], &ticks[i]);
            if ((i > 0) && (strcmp(ticks[i].label, ticks[i - 1].label) == 0)) repeats++;
        }
        major = best;
        if ((repeats == 0) || lastResort) break;
        rejected[best] = 1;
        major = -1;
    }

    // Record which intervals have major ticks. Where steps are unevenly spaced, fit them in wherever there is room.
    for (int i = 0; i < Nsmp; i++) chosen[0][i] = chosen[1][i] = -1;
    if (uniform) {
        if (major < 0) goto CLEANUP;
        for (int i = 0; i < Nticks; i++) chosen[1][schemes[major].list[i]] = major;
    } else {
        fillGreedily(schemes, Nschemes, smp, Nsmp, ppl_max(1.1 * gapLabel, 0.7 * spacing / length), chosen[1]);
        Nticks = 0;
        for (int i = 0; i < Nsmp; i++) Nticks += (chosen[1][i] >= 0);
        ticks = (StepSample *) ppl_memAlloc((Nticks + 1) * sizeof(StepSample));
        if ((Nticks == 0) || (ticks == NULL)) goto CLEANUP;
        for (int i = 0, j = 0; i < Nsmp; i++) {
            const int k = chosen[1][i];
            if (k < 0) continue;
            locateStep(&s, &smp[i], &smp[i + 1], pattern, &tokens[schemes[k].token], &schemes[k], &ticks[j++]);
        }
    }

    // Place minor ticks using the finest scheme which fits, and which includes all the major ticks
    if (AutoTicks[0]) {
        if (uniform) {
            int minor = -1;
            for (int i = 0; i < Nschemes; i++)
                if ((schemes[i].N > Nticks) && (schemes[i].minGap >= gapMinor) &&
                    ((minor < 0) || (schemes[i].N > schemes[minor].N)) &&
                    isSubset(schemes[major].list, Nticks, schemes[i].list, schemes[i].N))
                    minor = i;
            for (int i = 0; (minor >= 0) && (i < schemes[minor].N); i++)
                chosen[0][schemes[minor].list[i]] = minor;
        } else {
            memcpy(chosen[0], chosen[1], Nsmp * sizeof(int));
            fillGreedily(schemes, Nschemes, smp, Nsmp, gapMinor, chosen[0]);
        }
    }

    // Output the lists of ticks
    for (int MajMin = 0; MajMin < 2; MajMin++) {
        int N = 0, j = 0;
        if (!AutoTicks[MajMin]) continue;
        // Minor ticks are not needed where there are already major ticks
        for (int i = 0; i < Nsmp; i++) N += (chosen[MajMin][i] >= 0) && ((MajMin == 1) || (chosen[1][i] < 0));
        double *positions = (double *) ppl_memAlloc_incontext((N + 1) * sizeof(double), OutContext);
        char **labels = (char **) ppl_memAlloc_incontext((N + 1) * sizeof(char *), OutContext);
        if ((positions == NULL) || (labels == NULL)) goto CLEANUP;
        for (int i = 0; i < Nsmp; i++) {
            const int k = chosen[MajMin][i];
            if ((k < 0) || ((MajMin == 0) && (chosen[1][i] >= 0))) continue;
            if (MajMin == 0) {
                StepSample tick;
                locateStep(&s, &smp[i], &smp[i + 1], pattern, &tokens[schemes[k].token], &schemes[k], &tick);
                positions[j] = tick.pos;
                labels[j] = "";
            } else {
                positions[j] = ticks[j].pos;
                labels[j] = (char *) ppl_memAlloc_incontext(strlen(ticks[j].label) + 1, OutContext);
                if (labels[j] == NULL) goto CLEANUP;
                strcpy(labels[j], ticks[j].label);
            }
            j++;
        }
        labels[j] = NULL;
        if (MajMin == 0) {
            axis->MTickListPositions = positions;
            axis->MTickListStrings = labels;
        } else {
            axis->TickListPositions = positions;
            axis->TickListStrings = labels;
        }
    }
    status = TICKSTEPS_DONE;

CLEANUP:
    // Restore the original value of x (or y/z), and delete the rough workspace
    ppl_contextRestoreVarPointer(c, VarName, &DummyTemp);
    ppl_memAlloc_AscendOutOfContext(ContextRough);
    return status;
}
