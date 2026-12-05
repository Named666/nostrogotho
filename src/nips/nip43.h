/* nip43 - NIP-43 relay membership: the calls NIP-86 makes (see nip43.c). */
#ifndef NIP43_H_
#define NIP43_H_

#include <stdbool.h>

/* Membership is on (nip43 = 1 and a relay signing key). */
bool nip43_active(void);
bool nip43_is_member(const char *pk);
/* Writer thread, inside the batch transaction: publish a new 13534 member
 * list (roles from NIP-86 assignments), a 33534 role definition, or the
 * removal of one (the stored 33534 is deleted and a kind 5 request for its
 * address is published). false on failure (nothing usable was emitted). */
bool nip43_publish_members(void);
bool nip43_publish_role(const char *id, const char *label, const char *description, int color, int order);
bool nip43_delete_role(const char *id);

#endif /* NIP43_H_ */
