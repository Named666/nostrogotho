#ifndef NIP17_H_
#define NIP17_H_
#include <stdbool.h>
#include "nostrogotho.h"
/* Enforce authenticated-recipient delivery for gift-wrap events. */
bool nip17_can_deliver(const event_t *event, const char *authenticated_pubkey);
/* Kinds readable only by an authenticated involved pubkey (4, 1059, 21059). */
bool nip17_restricted_kind(int kind);
#endif /* NIP17_H_ */