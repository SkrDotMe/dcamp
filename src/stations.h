/*
 * Search in the public station directory of radio-browser.info.
 *
 * A search runs on a thread of its own, one at a time; a new one replaces the
 * old. Nothing is sent before the user asks for it. Stations that the player
 * cannot decode are left out.
 */
#ifndef STATIONS_H
#define STATIONS_H

#include "common.h"

typedef struct {
    char *name, *url;
    char *about;     /* country and styles */
    char format[12]; /* "MP3 128" */
} radio_station;

typedef struct {
    radio_station *v;
    size_t n, cap;
    bool unsupported; /* some use AAC or HLS and were left out */
    char error[200];    /* "" if the search succeeded */
} station_list;

void stations_init(void);
void stations_shutdown(void);
int stations_event_fd(void);

/* The query may contain a country, in English or its own language or as a code
 * of two letters, and words from the name or style. An empty one finds what is
 * popular in the country of the user, as far as the locale tells. */
void stations_search(const char *query);
bool stations_busy(void);
/* Hands over the result of a finished search. Returns false if there is none. */
bool stations_poll(station_list *out);
void station_list_free(station_list *l);

/* The country in a query as a code of two letters, or NULL. Copies the other
 * words into rest. */
const char *stations_country(const char *query, char *rest, size_t size);
/* The English name of a country, "" if unknown. */
const char *stations_country_name(const char *code);
/* The country of the locale or NULL. */
const char *stations_home(void);

/* Address of another server, for tests; NULL for the public ones. */
extern const char *stations_server;

#endif
