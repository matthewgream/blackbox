/* example blackbox record definitions (for csv2json) */

// @blackbox tag=LC
typedef struct { uint8_t reason; uint16_t bootcount; } lc_event_t;

// @blackbox tag=MSH
typedef struct { uint32_t rx; uint32_t tx; uint32_t drop; int16_t rssi; } msh_t;

/* A record carrying a station id, to show the one case where a numeric C field does NOT become a
   JSON number: a value the record spelled `0x…` keeps its spelling. `station` stays a string,
   `sequence` beside it becomes 4660 -- same C type, different kind of thing. */
// @blackbox tag=FRX
typedef struct { uint16_t station; uint16_t sequence; int16_t rssi; uint8_t len; } frx_t;
