// eps_plot_ticking_steps.h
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

#ifndef _PPL_EPS_PLOT_TICKING_STEPS_H
#define _PPL_EPS_PLOT_TICKING_STEPS_H 1

#include "epsMaker/eps_comm.h"
#include "settings/settings.h"

// Values returned by eps_plot_ticking_steps()
#define TICKSTEPS_DONE   0 // Ticks have been placed on the axis
#define TICKSTEPS_CONT   1 // The labels along the axis vary continuously; they do not change in discrete steps
#define TICKSTEPS_FAILED 2 // There are no suitable discrete steps to mark; space ticks evenly instead

int eps_plot_ticking_steps(EPSComm *x, pplset_axis *axis, const unsigned char *AutoTicks, int force);

#endif
