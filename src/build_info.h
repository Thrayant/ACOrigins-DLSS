#pragma once

// The build marker. BUMP THIS ON EVERY BUILD YOU ASK THE USER TO RUN.
//
// This is not ceremony. Roughly a third of "your fix didn't work" reports on the previous project
// were a stale binary that never got copied. The first line of the log names the build; if it does
// not name the build you just made, stop and fix the deploy before reading anything else.
#define DLSSDX11_BUILD "P4-032"

#define DLSSDX11_NAME "ACOrigins-DLSS"
#define DLSSDX11_DESCRIPTION "DLSS Super Resolution for Assassin's Creed Origins (native D3D11)"
