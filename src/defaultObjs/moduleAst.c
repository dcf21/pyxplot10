// moduleAst.c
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

// The ast module of astronomical functions: cosmological distances, ages and redshifts in a Lambda-CDM universe, the
// sidereal time, and the phase of the Moon. The cosmological functions integrate the Friedmann equation numerically
// using GSL.

#include <stdlib.h>
#include <stdio.h>
#include <limits.h>
#include <math.h>

#include <gsl/gsl_const_mksa.h>
#include <gsl/gsl_integration.h>
#include <gsl/gsl_math.h>
#include <gsl/gsl_roots.h>

#include "defaultObjs/physConstants.h"
#include "coreUtils/dict.h"

#include "settings/settings.h"

#include "stringTools/asciidouble.h"

#include "userspace/pplObj.h"
#include "userspace/pplObjFunc.h"
#include "userspace/unitsArithmetic.h"

#include "defaultObjs/moduleAst.h"
#include "defaultObjs/defaultFuncs.h"
#include "defaultObjs/defaultFuncsChecks.h"

// Lambda Cold Dark Matter Cosmology Engine

typedef struct Lcdm_comm {
    double OmegaM, OmegaL, H, t;
} Lcdm_comm;

//! __Lcdm_DA_integrand - The integrand used to compute the angular-size distance in a Lambda-CDM cosmology, 1/E(z),
//! following Hogg (1999), astro-ph/9905116. Passed to the GSL integration routines.
//! \param [in] z - Redshift
//! \param [in] params - Pointer to an Lcdm_comm structure holding the cosmological parameters
//! \return The value of the integrand

double __Lcdm_DA_integrand(const double z, void *params) {
    // All equations below are from
    // Distance Measured in Cosmology
    // David W. Hogg
    // http://arxiv.org/abs/astro-ph/9905116
    const Lcdm_comm *p = (Lcdm_comm *) params;
    return 1.0 /
            sqrt(p->OmegaM * pow(1 + z, 3) +
                 p->OmegaL); // Eq (14), as substituted into eq (15) and (16). Assume omega_k is zero
}

//! __Lcdm_t_integrand - The integrand used to compute the age of the Universe at a given redshift in a Lambda-CDM
//! cosmology, following Carroll & Press, equation (16). Passed to the GSL integration routines. The variable of
//! integration is ln(1+z), over which the integrand varies smoothly even at very high redshifts.
//! \param [in] u - The natural logarithm of one plus the redshift
//! \param [in] params - Pointer to an Lcdm_comm structure holding the cosmological parameters
//! \return The value of the integrand

double __Lcdm_t_integrand(const double u, void *params) {
    // The equations for the following are taken from:
    // THE COSMOLOGICAL CONSTANT
    // Sean M. Carroll and William H. Press
    // http://nedwww.ipac.caltech.edu/level5/Carroll/frames.html
    const Lcdm_comm *p = (Lcdm_comm *) params;
    const double z = expm1(u);
    return pow(pow(1 + z, 2) * (1 + p->OmegaM * z) - z * (2 + z) * p->OmegaL, -0.5); // Equation (16), with dz=(1+z)du
}


//! Lcdm_age - Compute the current age of the Universe in a Lambda-CDM cosmology, using the approximation of Carroll
//! & Press
//! \param [in] H - The Hubble constant, in s^-1
//! \param [in] OmegaM - The density of matter, as a fraction of the critical density
//! \param [in] OmegaL - The density of dark energy, as a fraction of the critical density
//! \return The age of the Universe, in seconds

double Lcdm_age(const double H, const double OmegaM, const double OmegaL) {
    const double OmegaA = OmegaM - 0.3 * (OmegaM + OmegaL) + 0.3;
    if (fabs(1.0 - OmegaA) < 1e-9) return 2.0 / 3.0 / H; // The limit of the expressions below as OmegaA tends to one
    if (OmegaA <= 1.0) return 2.0 / 3.0 / H * gsl_asinh(sqrt(fabs(1.0 - OmegaA) / OmegaA)) / sqrt(fabs(1.0 - OmegaA));
    else return 2.0 / 3.0 / H * asin(sqrt(fabs(1.0 - OmegaA) / OmegaA)) / sqrt(fabs(1.0 - OmegaA));
}

//! Lcdm_DA - Compute the angular-size distance to an object at a given redshift in a Lambda-CDM cosmology
//! \param [in] z - The redshift of the object
//! \param [in] H - The Hubble constant, in s^-1
//! \param [in] OmegaM - The density of matter, as a fraction of the critical density
//! \param [in] OmegaL - The density of dark energy, as a fraction of the critical density
//! \return The angular-size distance, in metres, or NaN if it could not be computed

double Lcdm_DA(const double z, const double H, const double OmegaM, const double OmegaL) {
    Lcdm_comm p;
    gsl_function fn;
    double result, error;

    // Only positive redshifts have a distance; the integrand needs the densities of matter and dark energy
    if (z <= 0) return GSL_NAN;
    p.OmegaM = OmegaM;
    p.OmegaL = OmegaL;

    // Integrate numerically, with GSL's workspace for up to 1000 subintervals
    gsl_integration_workspace *ws = gsl_integration_workspace_alloc(1000);
    fn.function = &__Lcdm_DA_integrand;
    fn.params = &p;
    gsl_integration_qags(&fn, 1e-8, z, 0, 1e-7, 1000, ws, &result, &error);
    gsl_integration_workspace_free(ws);
    ws = NULL;

    if ((result <= 0) || (error > result * 0.01)) return GSL_NAN; // Something went wrong
    return (PPL_CONST_C / H) * result / (1 + z);
}

//! Lcdm_t_from_z - Compute the age of the Universe at a given redshift in a Lambda-CDM cosmology
//! \param [in] z - The redshift
//! \param [in] H - The Hubble constant, in s^-1
//! \param [in] OmegaM - The density of matter, as a fraction of the critical density
//! \param [in] OmegaL - The density of dark energy, as a fraction of the critical density
//! \return The age of the Universe at redshift <z>, in seconds, or NaN if it could not be computed

double Lcdm_t_from_z(const double z, const double H, const double OmegaM, const double OmegaL) {
    Lcdm_comm p;
    gsl_function fn;
    double result, error;

    // Only positive redshifts have a look-back time; the integrand needs the densities of matter and dark energy
    if (z <= 0) return GSL_NAN;
    p.OmegaM = OmegaM;
    p.OmegaL = OmegaL;

    // Integrate numerically, with GSL's workspace for up to 1000 subintervals
    gsl_integration_workspace *ws = gsl_integration_workspace_alloc(1000);
    fn.function = &__Lcdm_t_integrand;
    fn.params = &p;
    gsl_integration_qags(&fn, 0, log1p(z), 0, 1e-9, 1000, ws, &result, &error);
    gsl_integration_workspace_free(ws);
    ws = NULL;

    if ((result <= 0) || (error > result * 0.01)) return GSL_NAN; // Something went wrong
    return (1 / H) * result;
}

//! __Lcdm_z_from_t_slave - The function whose root is found by Lcdm_z_from_t(), which is the difference between the
//! look-back time at a trial redshift and the target look-back time
//! \param [in] z - The base-10 logarithm of the trial redshift
//! \param [in] params - Pointer to an Lcdm_comm structure holding the cosmological parameters and the target time
//! \return The time at the trial redshift minus the target time, as a fraction of the target time

double __Lcdm_z_from_t_slave(const double z, void *params) {
    const Lcdm_comm *p = (Lcdm_comm *) params;
    return Lcdm_t_from_z(pow(10.0, z), p->H, p->OmegaM, p->OmegaL) / p->t - 1;
}

//! Lcdm_z_from_t - Compute the redshift with a given look-back time, in a Lambda-CDM cosmology, by numerically
//! inverting Lcdm_t_from_z()
//! \param [in] t - The look-back time, in seconds
//! \param [in] H - The Hubble constant, in s^-1
//! \param [in] OmegaM - The density of matter, as a fraction of the critical density
//! \param [in] OmegaL - The density of dark energy, as a fraction of the critical density
//! \return The redshift, or NaN if it could not be computed

double Lcdm_z_from_t(const double t, const double H, const double OmegaM, const double OmegaL) {
    // The look-back time always increases with redshift, so search for the redshift in log(z) with Brent's method
    double zMin = -6.0, zMax = 8.0;
    Lcdm_comm p;
    gsl_function fn;

    // Times in the future have no redshift
    if (t <= 0) return GSL_NAN;
    p.OmegaM = OmegaM;
    p.OmegaL = OmegaL;
    p.H = H;
    p.t = t;
    fn.function = &__Lcdm_z_from_t_slave;
    fn.params = &p;

    // Fail if the redshift is not between the limits of the search, e.g. because the time is before the Big Bang
    if (!((GSL_FN_EVAL(&fn, zMin) <= 0) && (GSL_FN_EVAL(&fn, zMax) >= 0))) return GSL_NAN;
    gsl_root_fsolver *s = gsl_root_fsolver_alloc(gsl_root_fsolver_brent);
    if (s == NULL) return GSL_NAN;
    int status = gsl_root_fsolver_set(s, &fn, zMin, zMax);

    // Iterate until the interval containing the root is small enough
    for (int iter = 0; (iter < 100) && (status == GSL_SUCCESS); iter++) {
        status = gsl_root_fsolver_iterate(s);
        zMin = gsl_root_fsolver_x_lower(s);
        zMax = gsl_root_fsolver_x_upper(s);
        if (gsl_root_test_interval(zMin, zMax, 1e-9, 0.0) == GSL_SUCCESS) break;
    }
    const double z = gsl_root_fsolver_root(s);
    gsl_root_fsolver_free(s);
    s = NULL;
    return (status == GSL_SUCCESS) ? pow(10.0, z) : GSL_NAN;
}

// Lambda Cold Dark Matter Cosmology Wrappers


//! checkLcdmInputs - Check the cosmological parameters passed to a function which uses a Lambda-CDM cosmology: the
//! Hubble constant, which may be dimensionless (in km/s/Mpc), and the dimensionless density parameters w_m and w_l
//! \param [in] f - The call to the built-in function
//! \param [in] h0Index - The index of the argument which is the Hubble constant; w_m and w_l follow it
//! \param [in] h0Position - The position of the Hubble constant in the argument list, e.g. "first", for error messages
//! \return Zero if the arguments are acceptable, or nonzero if not (and this has been reported)

static int checkLcdmInputs(pplFuncCall *f, const int h0Index, const char *h0Position) {
    pplObj *in = f->in;
    if (ppl_funcCheckUnit(f, &in[h0Index], h0Position, "a recession velocity per unit distance", UNIT_TIME, -1))
        return 1;
    if (in[h0Index].dimensionless) in[h0Index].real *= 1e3 / (PPL_CONST_PARSEC * 1e6); // From km/s/Mpc
    // The densities of matter and dark energy must be dimensionless
    if (!(in[h0Index + 1].dimensionless && in[h0Index + 2].dimensionless)) {
        ppl_funcError(f->status, f->errType, f->errText, ERR_UNIT,
                "The %s function can only act upon dimensionless values for w_m and w_l. Supplied values "
                "have dimensions of <%s> and <%s>.",
                f->description, ppl_printUnit(f->c, &in[h0Index + 1], NULL, NULL, 0, 1, 0),
                ppl_printUnit(f->c, &in[h0Index + 2], NULL, NULL, 1, 1, 0));
        return 1;
    }
    return 0;
}

//! checkRedshift - Check that the first argument of a built-in function, a redshift, is dimensionless
//! \param [in] f - The call to the built-in function
//! \return Zero if the argument is acceptable, or nonzero if not (and this has been reported)

static int checkRedshift(const pplFuncCall *f) {
    if (f->in[0].dimensionless) return 0;
    ppl_funcError(f->status, f->errType, f->errText, ERR_UNIT,
            "The %s function can only act upon dimensionless values for redshift. Supplied value has "
            "dimensions of <%s>.",
            f->description, ppl_printUnit(f->c, &f->in[0], NULL, NULL, 0, 1, 0));
    return 1;
}

//! pplfunc_Lcdm_age - Implement the function ast.Lcdm_age(H0,w_m,w_l) in the ast module, which returns the current age
//! of the Universe in an L_CDM cosmology
//! \param [in] c - The Pyxplot context
//! \param [in|out] in - Array of the arguments passed to the function, in[0] to in[nArgs-1]. The return value
//! is written into in[-1] (OUTPUT).
//! \param [in] nArgs - The number of arguments passed to the function
//! \param [out] status - Set to one if an error occurred
//! \param [out] errType - Set to the type of error, one of the ERR_* constants, if an error occurred
//! \param [out] errText - Character buffer into which to write an error message, if an error occurred

void pplfunc_Lcdm_age(ppl_context *c, pplObj *in, const int nArgs, int *status, int *errType, char *errText) {
    const char *FunctionDescription = "Lcdm_age(H0,w_m,w_l)";
    pplFuncCall call = {c, in, status, errType, errText, FunctionDescription};
    if (checkLcdmInputs(&call, 0, "first")) return;
    OUTPUT.real = Lcdm_age(in[0].real, in[1].real, in[2].real);
    ppl_funcSetOutputUnit(c, &OUTPUT, UNIT_TIME);
    if (ppl_funcCheckOutput(&call)) return;
}

//! pplfunc_Lcdm_angscale - Implement the function ast.Lcdm_angscale(z,H0,w_m,w_l) in the ast module, which returns the
//! angular scale of the sky in distance per unit angle for an L_CDM cosmology
//! \param [in] c - The Pyxplot context
//! \param [in|out] in - Array of the arguments passed to the function, in[0] to in[nArgs-1]. The return value
//! is written into in[-1] (OUTPUT).
//! \param [in] nArgs - The number of arguments passed to the function
//! \param [out] status - Set to one if an error occurred
//! \param [out] errType - Set to the type of error, one of the ERR_* constants, if an error occurred
//! \param [out] errText - Character buffer into which to write an error message, if an error occurred

void pplfunc_Lcdm_angscale(ppl_context *c, pplObj *in, const int nArgs, int *status, int *errType, char *errText) {
    const char *FunctionDescription = "Lcdm_age(z,H0,w_m,w_l)";
    pplFuncCall call = {c, in, status, errType, errText, FunctionDescription};
    if (checkLcdmInputs(&call, 1, "second")) return;
    if (checkRedshift(&call)) return;
    OUTPUT.real = Lcdm_DA(in[0].real, in[1].real, in[2].real, in[3].real);
    ppl_funcSetOutputUnit(c, &OUTPUT, UNIT_LENGTH);
    OUTPUT.exponent[UNIT_ANGLE] = -1;
    if (ppl_funcCheckOutput(&call)) return;
}

//! pplfunc_Lcdm_DA - Implement the function ast.Lcdm_DA(z,H0,w_m,w_l) in the ast module, which returns the angular size
//! distance corresponding to redshift z in an L_CDM cosmology
//! \param [in] c - The Pyxplot context
//! \param [in|out] in - Array of the arguments passed to the function, in[0] to in[nArgs-1]. The return value
//! is written into in[-1] (OUTPUT).
//! \param [in] nArgs - The number of arguments passed to the function
//! \param [out] status - Set to one if an error occurred
//! \param [out] errType - Set to the type of error, one of the ERR_* constants, if an error occurred
//! \param [out] errText - Character buffer into which to write an error message, if an error occurred

void pplfunc_Lcdm_DA(ppl_context *c, pplObj *in, const int nArgs, int *status, int *errType, char *errText) {
    const char *FunctionDescription = "Lcdm_DA(z,H0,w_m,w_l)";
    pplFuncCall call = {c, in, status, errType, errText, FunctionDescription};
    if (checkLcdmInputs(&call, 1, "second")) return;
    if (checkRedshift(&call)) return;
    OUTPUT.real = Lcdm_DA(in[0].real, in[1].real, in[2].real, in[3].real);
    ppl_funcSetOutputUnit(c, &OUTPUT, UNIT_LENGTH);
    if (ppl_funcCheckOutput(&call)) return;
}

//! pplfunc_Lcdm_DL - Implement the function ast.Lcdm_DL(z,H0,w_m,w_l) in the ast module, which returns the luminosity
//! distance corresponding to redshift z in an L_CDM cosmology
//! \param [in] c - The Pyxplot context
//! \param [in|out] in - Array of the arguments passed to the function, in[0] to in[nArgs-1]. The return value
//! is written into in[-1] (OUTPUT).
//! \param [in] nArgs - The number of arguments passed to the function
//! \param [out] status - Set to one if an error occurred
//! \param [out] errType - Set to the type of error, one of the ERR_* constants, if an error occurred
//! \param [out] errText - Character buffer into which to write an error message, if an error occurred

void pplfunc_Lcdm_DL(ppl_context *c, pplObj *in, const int nArgs, int *status, int *errType, char *errText) {
    const char *FunctionDescription = "Lcdm_DL(z,H0,w_m,w_l)";
    pplFuncCall call = {c, in, status, errType, errText, FunctionDescription};
    if (checkLcdmInputs(&call, 1, "second")) return;
    if (checkRedshift(&call)) return;
    OUTPUT.real = Lcdm_DA(in[0].real, in[1].real, in[2].real, in[3].real) * pow(1 + in[0].real, 2);
    ppl_funcSetOutputUnit(c, &OUTPUT, UNIT_LENGTH);
    if (ppl_funcCheckOutput(&call)) return;
}

//! pplfunc_Lcdm_DM - Implement the function ast.Lcdm_DM(z,H0,w_m,w_l) in the ast module, which returns the comoving
//! distance corresponding to redshift z in an L_CDM cosmology
//! \param [in] c - The Pyxplot context
//! \param [in|out] in - Array of the arguments passed to the function, in[0] to in[nArgs-1]. The return value
//! is written into in[-1] (OUTPUT).
//! \param [in] nArgs - The number of arguments passed to the function
//! \param [out] status - Set to one if an error occurred
//! \param [out] errType - Set to the type of error, one of the ERR_* constants, if an error occurred
//! \param [out] errText - Character buffer into which to write an error message, if an error occurred

void pplfunc_Lcdm_DM(ppl_context *c, pplObj *in, const int nArgs, int *status, int *errType, char *errText) {
    const char *FunctionDescription = "Lcdm_DM(z,H0,w_m,w_l)";
    pplFuncCall call = {c, in, status, errType, errText, FunctionDescription};
    if (checkLcdmInputs(&call, 1, "second")) return;
    if (checkRedshift(&call)) return;
    OUTPUT.real = Lcdm_DA(in[0].real, in[1].real, in[2].real, in[3].real) * (1 + in[0].real);
    ppl_funcSetOutputUnit(c, &OUTPUT, UNIT_LENGTH);
    if (ppl_funcCheckOutput(&call)) return;
}

//! pplfunc_Lcdm_t - Implement the function ast.Lcdm_t(z,H0,w_m,w_l) in the ast module, which returns the lookback time
//! corresponding to redshift z in an L_CDM cosmology
//! \param [in] c - The Pyxplot context
//! \param [in|out] in - Array of the arguments passed to the function, in[0] to in[nArgs-1]. The return value
//! is written into in[-1] (OUTPUT).
//! \param [in] nArgs - The number of arguments passed to the function
//! \param [out] status - Set to one if an error occurred
//! \param [out] errType - Set to the type of error, one of the ERR_* constants, if an error occurred
//! \param [out] errText - Character buffer into which to write an error message, if an error occurred

void pplfunc_Lcdm_t(ppl_context *c, pplObj *in, const int nArgs, int *status, int *errType, char *errText) {
    const char *FunctionDescription = "Lcdm_t(z,H0,w_m,w_l)";
    pplFuncCall call = {c, in, status, errType, errText, FunctionDescription};
    if (checkLcdmInputs(&call, 1, "second")) return;
    if (checkRedshift(&call)) return;
    OUTPUT.real = Lcdm_t_from_z(in[0].real, in[1].real, in[2].real, in[3].real);
    ppl_funcSetOutputUnit(c, &OUTPUT, UNIT_TIME);
    if (ppl_funcCheckOutput(&call)) return;
}

//! pplfunc_Lcdm_z - Implement the function ast.Lcdm_z(t,H0,w_m,w_l) in the ast module, which returns the redshift
//! corresponding to a lookback time t in an L_CDM cosmology
//! \param [in] c - The Pyxplot context
//! \param [in|out] in - Array of the arguments passed to the function, in[0] to in[nArgs-1]. The return value
//! is written into in[-1] (OUTPUT).
//! \param [in] nArgs - The number of arguments passed to the function
//! \param [out] status - Set to one if an error occurred
//! \param [out] errType - Set to the type of error, one of the ERR_* constants, if an error occurred
//! \param [out] errText - Character buffer into which to write an error message, if an error occurred

void pplfunc_Lcdm_z(ppl_context *c, pplObj *in, const int nArgs, int *status, int *errType, char *errText) {
    const char *FunctionDescription = "Lcdm_z(t,H0,w_m,w_l)";
    pplFuncCall call = {c, in, status, errType, errText, FunctionDescription};
    if (checkLcdmInputs(&call, 1, "second")) return;
    if (ppl_funcCheckUnit(&call, &in[0], "first", "a time", UNIT_TIME, 1)) return;
    OUTPUT.real = Lcdm_z_from_t(in[0].real, in[1].real, in[2].real, in[3].real);
    if (ppl_funcCheckOutput(&call)) return;
}

//! pplfunc_sidereal_time - Implement the function ast.siderealTime(d) in the ast module, which returns the sidereal
//! time at Greenwich at time d, specified either as a date object or a Unix time
//! \param [in] c - The Pyxplot context
//! \param [in|out] in - Array of the arguments passed to the function, in[0] to in[nArgs-1]. The return value
//! is written into in[-1] (OUTPUT).
//! \param [in] nArgs - The number of arguments passed to the function
//! \param [out] status - Set to one if an error occurred
//! \param [out] errType - Set to the type of error, one of the ERR_* constants, if an error occurred
//! \param [out] errText - Character buffer into which to write an error message, if an error occurred

void pplfunc_sidereal_time(ppl_context *c, pplObj *in, const int nArgs, int *status, int *errType, char *errText) {
    // The argument must be a date, or a unix time given as a number
    const char *FunctionDescription = "siderealTime(d)";
    pplFuncCall call = {c, in, status, errType, errText, FunctionDescription};
    // Check the type of the argument
    if ((nArgs != 1) || ((in[0].objType != PPLOBJ_NUM) && (in[0].objType != PPLOBJ_DATE))) {
        ppl_funcError(status, errType, errText, ERR_TYPE,
                "The function %s requires a date object or numeric Unix time as its first argument; supplied argument had type <%s>.",
                FunctionDescription, pplObjTypeNames[in[0].objType]);
        return;
    }
    if (ppl_funcCheckFinite(&call, 1)) return;
    if (ppl_funcCheckDimensionless(&call, 1)) return;
    // The time must be real
    if ((in[0].flagComplex)) {
        {
            ppl_funcNeedsRealArguments(&call);
            return;
        }
    } else {
        {
            const double JD = in->real / 86400.0 + 40587.5;
            const double T = (JD - 51545.0) / 36525.0; // See pages 87-88 of Astronomical Algorithms, by Jean Meeus
            OUTPUT.real = fmod(M_PI / 180 *
                                       (280.46061837 + 360.98564736629 * (JD - 51545.0) + 0.000387933 * T * T +
                                        T * T * T / 38710000.0),
                               2 * M_PI);
        }
    }
    ppl_funcSetOutputUnit(c, &OUTPUT, UNIT_ANGLE);
    if (ppl_funcCheckOutput(&call)) return;
}

//! pplfunc_moonphase - Implement the function ast.moonPhase(d) in the ast module, which returns the phase of the Moon
//! at time d, specified either as a date object or a Unix time
//! \param [in] c - The Pyxplot context
//! \param [in|out] in - Array of the arguments passed to the function, in[0] to in[nArgs-1]. The return value
//! is written into in[-1] (OUTPUT).
//! \param [in] nArgs - The number of arguments passed to the function
//! \param [out] status - Set to one if an error occurred
//! \param [out] errType - Set to the type of error, one of the ERR_* constants, if an error occurred
//! \param [out] errText - Character buffer into which to write an error message, if an error occurred

void pplfunc_moonphase(ppl_context *c, pplObj *in, const int nArgs, int *status, int *errType, char *errText) {
    // The argument must be a date, or a unix time given as a number
    const char *FunctionDescription = "moonPhase(d)";
    pplFuncCall call = {c, in, status, errType, errText, FunctionDescription};
    // Check the type of the argument
    if ((nArgs != 1) || ((in[0].objType != PPLOBJ_NUM) && (in[0].objType != PPLOBJ_DATE))) {
        ppl_funcError(status, errType, errText, ERR_TYPE,
                "The function %s requires a date object or numeric Unix time as its first argument; supplied argument had type <%s>.",
                FunctionDescription, pplObjTypeNames[in[0].objType]);
        return;
    }
    if (ppl_funcCheckFinite(&call, 1)) return;
    if (ppl_funcCheckDimensionless(&call, 1)) return;
    // The time must be real
    if ((in[0].flagComplex)) {
        {
            ppl_funcNeedsRealArguments(&call);
            return;
        }
    } else {
        {
            const double JD = in->real / 86400.0 + 40587.5;
            const double t = (JD - 51545) / 36525; // Time in Julian Centuries since 2000.0
            const double Msun = 2 * M_PI * fmod(0.993133 + 99.997361 * t, 1);
            const double Lsun = 2 * M_PI *
                    fmod(0.7859453 + Msun / (2 * M_PI) +
                                 (6893.0 * sin(Msun) + 72.0 * sin(2 * Msun) + 6191.2 * t) / 1296e3,
                         1);
            const double L0 = 2 * M_PI * fmod(0.606433 + 1336.855225 * t, 1);
            const double l = 2 * M_PI * fmod(0.374897 + 1325.552410 * t, 1);
            const double ls = 2 * M_PI * fmod(0.993133 + 99.997361 * t, 1);
            const double D = 2 * M_PI * fmod(0.827361 + 1236.853086 * t, 1);
            const double F = 2 * M_PI * fmod(0.259086 + 1342.227825 * t, 1);
            const double dL = 22640 * sin(l) - 4586 * sin(l - 2 * D) + 2370 * sin(2 * D) + 769 * sin(2 * l) -
                    668 * sin(ls) - 412 * sin(2 * F) - 212 * sin(2 * l - 2 * D) - 206 * sin(l + ls - 2 * D) +
                    192 * sin(l + 2 * D) - 165 * sin(ls - 2 * D) - 125 * sin(D) - 110 * sin(l + ls) +
                    148 * sin(l - ls) - 55 * sin(2 * F - 2 * D);
            OUTPUT.real = fmod(L0 + dL / 1296e3 * 2 * M_PI - Lsun, 2 * M_PI);
            while (OUTPUT.real < 0) OUTPUT.real += 2 * M_PI;
        }
    }
    ppl_funcSetOutputUnit(c, &OUTPUT, UNIT_ANGLE);
    if (ppl_funcCheckOutput(&call)) return;
}
