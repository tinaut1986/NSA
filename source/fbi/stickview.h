#pragma once

#include <stdbool.h>

#include <3ds.h>

// One stick's zones (remapips.h: its dead zone and its full reach, in stick units, 0 = off) on a screen of their own:
// the stick drawn large with both zones, where it is now and what a game sees of it, how far it has reached in each
// direction, and a calibration that measures it (let go, then turn it all the way round). Up and down choose a zone,
// left and right change it. `done` runs when the zones are kept (A or Save), not when the screen is left without them.
void stickview_open(const char* title, bool cstick, u8 inner, u8 outer, void* data, void (*done)(void* data, u8 inner, u8 outer));
