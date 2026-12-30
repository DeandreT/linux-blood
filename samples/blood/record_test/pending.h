/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BLOOD_RECORD_PENDING_H
#define BLOOD_RECORD_PENDING_H

#include "records.h"

#define RVP_CHANNEL 4
#define RVP_RIGHTS (RV_RIGHT(RV_PEEK) | RV_RIGHT(RV_RESERVE) | RV_RIGHT(RV_INSERT))

/* Trusted, owner-local authority. Never retain an offer pointer across calls. */
struct rvp_grant {
	struct rv_owner *owner;
	u16 generation, rights;
	u8 id;
};

struct rvp_call {
	struct rv_owner *owner;
	struct rvp_grant grant;
	u8 phase;
};

int rvp_dispatch(struct rvp_call *tx, const struct bk_call *call,
		 const struct bk_request *req);
#endif
