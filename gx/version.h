/*
 * The version of Chromium NX: the NRO's own (build-nx.sh), what the menu
 * compares with the releases on GitHub (nx/update.c), and the release's tag
 * (scripts/release.py makes v<version>). Three numbers, major.minor.patch:
 * patch for fixes, minor for what is new. A build may be given another with
 * GX_VERSION=<version> (build-nx.sh), to test the updates.
 */
#ifndef GX_VERSION
#define GX_VERSION "0.2.0"
#endif
