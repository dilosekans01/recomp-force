/* Online rooms for local play (uds_online.c): uds.c's calls. A link to another copy is an address of its own
 * (127.255.0.N port 0); uds.c sends to it as to any other, and its messages come back through uds_online_deliver. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef _WIN32
#include <winsock2.h>
#else
#include <netinet/in.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define UO_INFO_MAX 904   /* a room's details: the host's beacon body (NetworkInfo 0x108 + 16 NodeInfo of 0x28) */

int uo_is_addr(const struct sockaddr_in *a);
/* (under uds's lock) a message to a link's address (unreliable: the game's packets and the pings); 0: not a link's */
int uo_send(const struct sockaddr_in *a, const uint8_t *buf, size_t n, int unreliable);
/* (under uds's lock) the game searched: the online rooms known, each with its link's address and its details */
int uo_scan(struct sockaddr_in *addrs, uint8_t (*infos)[UO_INFO_MAX], int cap);
/* (the network thread, once a second, under uds's lock) the host's room kept as the game's network is; joined: the
   address of the network this player is in or joining (NULL: none), its link kept, the others' closed */
void uo_tick(int hosting, const uint8_t *info, int ninfo, int players, int max, const struct sockaddr_in *joined);
/* (the network thread, uds's lock not held) the library's events */
void uo_poll(void);
intptr_t uo_wake_socket(void);   /* readable while events wait; -1 without online rooms */
void uo_route(const struct sockaddr_in *a, char *out, size_t n);   /* "direct" / "relay" for a link, else "" */

/* the menu (src/rf/overlay.cpp) */
int uds_online_available(void);   /* built with the WebRTC library */
int uds_online_room(char *code, size_t n, int *players, int *max);   /* the room this copy hosts (1), its code */
void uds_online_status(char *out, size_t n);   /* the room service's last refusal, in words ("" when none) */

#ifdef __cplusplus
}
#endif
