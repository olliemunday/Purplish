/*
 * mini-glib off Apple: miniglib.m as C (its Objective-C part, GRegex, is under __OBJC__ there and
 * comes from miniglib_regex.cpp here).
 *
 * License: GPL-2.0-or-later, as the rest of gles/ (vendor/COPYING).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1 /* vasprintf, strnlen */
#endif
#include "miniglib.m" /* NOLINT: compiled as C */
