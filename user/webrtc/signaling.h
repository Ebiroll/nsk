/* signaling: viewers find the board through MQTT, with ed25519 keys (see signaling.c) */
#pragma once
#include "peer.h"

/* keys; no network yet. takeover() is called when a new viewer ends the
   session of the one connected (peer_connection_close() calls no callback). */
void sig_start(PeerConnection *pc, const char *id, int pairing, void (*takeover)(void));
void sig_poll(void);            /* on the connection thread, between peer_connection_loop() calls */
void sig_lock(void);            /* around use of the connection from other threads */
void sig_unlock(void);
