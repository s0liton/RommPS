/* ES-DE's artwork for the games we download.
 *
 * ES-DE finds a game's pictures by name, no gamelist.xml needed:
 * <media>/<system>/<kind>/<folders under the system>/<game>.png, where
 * <game> is the file's name without its extension (a folder keeps its whole
 * name). So for each downloaded game under one of ES-DE's ROMs folders, what
 * RomM has (its cover, and what it keeps of ScreenScraper's: back cover, 3D
 * box, disc, wheel, fanart, mix image, title screen, screenshot) is put
 * there. Videos and manuals stay on RomM: too big to fetch unasked.
 *
 * A picture already there that we didn't put there (ES-DE's own scraper, or
 * the user's) is never replaced. Ours are listed in the state ("esde"), and
 * go when their game does, moves, or "esde_media" is turned off. A game's
 * artwork comes down again when RomM's changes (its cover stamp).
 *
 * All of it happens in the background, between syncs and downloads. Only on
 * machines with ES-DE (plat_info()->esde_dirs). */
#ifndef ROMM_ESDE_H
#define ROMM_ESDE_H

void esde_init(void);

/* The games here changed (a download, a removal, a move): look again soon. */
void esde_wake(void);

#endif
