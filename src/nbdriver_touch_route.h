/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef NBDRIVER_TOUCH_ROUTE_H
#define NBDRIVER_TOUCH_ROUTE_H

/* Frame policy shared by the kernel bridge and the host regression. No locks,
 * allocation, input-core calls or user pointers are allowed in this layer. */
#define NBDRIVER_ROUTE_AXES 14U
/* Hardware slot tables can exceed the userspace snapshot's contact count. */
#define NBDRIVER_ROUTE_SLOTS 32U
#define NBDRIVER_ROUTE_INPUT_MAX 768U
#define NBDRIVER_ROUTE_VALUES (NBDRIVER_ROUTE_INPUT_MAX + \
    NBDRIVER_ROUTE_SLOTS * (NBDRIVER_ROUTE_AXES + 2U) + 40U)
#define NBDRIVER_ROUTE_SYSTEM 1U
#define NBDRIVER_ROUTE_UI 2U

static const unsigned short nbdriver_route_axes[NBDRIVER_ROUTE_AXES] = {
	ABS_MT_TRACKING_ID, ABS_MT_POSITION_X, ABS_MT_POSITION_Y,
	ABS_MT_PRESSURE, ABS_MT_TOUCH_MAJOR, ABS_MT_TOUCH_MINOR,
	ABS_MT_WIDTH_MAJOR, ABS_MT_TOOL_TYPE, ABS_MT_WIDTH_MINOR,
	ABS_MT_ORIENTATION, ABS_MT_BLOB_ID, ABS_MT_DISTANCE,
	ABS_MT_TOOL_X, ABS_MT_TOOL_Y,
};
static const unsigned short nbdriver_route_keys[] = {
	BTN_TOUCH, BTN_TOOL_FINGER, BTN_TOOL_DOUBLETAP,
	BTN_TOOL_TRIPLETAP, BTN_TOOL_QUADTAP, BTN_TOOL_QUINTTAP,
};

struct nbdriver_route_contact {
	int value[NBDRIVER_ROUTE_AXES];
};

struct nbdriver_touch_route {
	struct nbdriver_touch_capture_rect rects[NBDRIVER_TOUCH_CAPTURE_RECTS];
	unsigned int rect_count;
	unsigned int owner[NBDRIVER_ROUTE_SLOTS];
	unsigned int contact_epoch[NBDRIVER_ROUTE_SLOTS];
	unsigned int epoch;
	int identity[NBDRIVER_ROUTE_SLOTS];
	int born_x[NBDRIVER_ROUTE_SLOTS], born_y[NBDRIVER_ROUTE_SLOTS];
	/* Replace output coordinates only. Physical MT state/snapshot remain
	 * untouched so release hands back the latest real finger position. */
	bool override_active;
	unsigned int override_virtual;
	int override_slot, override_id, override_x, override_y;
	int override_anchor_x, override_anchor_y;
	struct nbdriver_touch_capture_rect override_region;
    bool release_aim, release_done, release_passthrough;
    int release_x, release_y;
    unsigned long long release_expires_ns, now_ns;
    unsigned int release_frames;
	struct nbdriver_route_contact sent[NBDRIVER_ROUTE_SLOTS];
	int slot;
	unsigned int sent_keys;
	int sent_legacy[4];
	bool routing;
	struct input_value output[NBDRIVER_ROUTE_VALUES];
};

static bool nbdriver_route_inside(const struct nbdriver_touch_route *route,
	int x, int y)
{
	unsigned int i;
	for (i = 0; i < route->rect_count; ++i) {
		const struct nbdriver_touch_capture_rect *r = &route->rects[i];
		long long dx = 0, dy = 0;
		if (x < r->left || x >= r->right || y < r->top || y >= r->bottom)
			continue;
		if (!r->radius_x || !r->radius_y)
			return true;
		if (x < r->left + r->radius_x)
			dx = (long long)r->left + r->radius_x - x;
		else if (x > r->right - r->radius_x)
			dx = (long long)x - r->right + r->radius_x;
		if (y < r->top + r->radius_y)
			dy = (long long)r->top + r->radius_y - y;
		else if (y > r->bottom - r->radius_y)
			dy = (long long)y - r->bottom + r->radius_y;
		dx = dx * 1024 / r->radius_x;
		dy = dy * 1024 / r->radius_y;
		if (dx * dx + dy * dy <= 1024LL * 1024)
			return true;
	}
	return false;
}

static void nbdriver_route_seed(struct nbdriver_touch_route *route,
	const struct nbdriver_route_contact *contacts, unsigned int slots,
	int slot, unsigned int keys)
{
	unsigned int i;
	for (i = 0; i < slots; ++i) {
		route->identity[i] = contacts[i].value[0];
		route->owner[i] = NBDRIVER_ROUTE_SYSTEM;
		route->sent[i] = contacts[i];
		route->born_x[i] = contacts[i].value[1];
		route->born_y[i] = contacts[i].value[2];
	}
	route->slot = slot;
	route->sent_keys = keys;
	route->routing = true;
}

static void nbdriver_route_emit(struct nbdriver_touch_route *route,
	unsigned int *count, unsigned int type, unsigned int code, int value)
{
	route->output[(*count)++] = (struct input_value) {
		.type = type, .code = code, .value = value,
	};
}

static bool nbdriver_route_touch_value(const struct input_value *v)
{
	unsigned int j;
	if (v->type == EV_KEY)
		for (j = 0; j < sizeof(nbdriver_route_keys) / sizeof(nbdriver_route_keys[0]); ++j)
			if (v->code == nbdriver_route_keys[j])
				return true;
	return v->type == EV_ABS && (v->code == ABS_MT_SLOT ||
		(v->code >= ABS_MT_FIRST && v->code <= ABS_MT_LAST) ||
		v->code == ABS_X || v->code == ABS_Y ||
		v->code == ABS_PRESSURE || v->code == ABS_TOOL_WIDTH);
}

/* Original input-core chunks (including its synthetic buffer-full flush)
 * must not publish a partial touch. Non-touch events retain their order. */
static unsigned int nbdriver_route_original(struct nbdriver_touch_route *route,
	const struct input_value *input, unsigned int count)
{
	unsigned int i, n = 0;
	for (i = 0; i < count; ++i) {
		const struct input_value *v = &input[i];
		if (!nbdriver_route_touch_value(v) && !(v->type == EV_SYN && v->code == SYN_REPORT))
			route->output[n++] = *v;
	}
	if (n)
		nbdriver_route_emit(route, &n, EV_SYN, SYN_REPORT, 0);
	return n;
}

/* input_pass_values runs under the real device's event_lock. Its MT table is
	 * the completed frame, so TRACKING_ID arriving before X/Y cannot leak a DOWN.
 * Rebuild only the touch portion; leave hardware and virtual MT state intact.
 * Every emitted MT attribute gets an explicit slot when needed, independent
 * of input core's separate (unfiltered) slot cache. */
static unsigned int nbdriver_route_frame(struct nbdriver_touch_route *route,
	const struct input_value *input, unsigned int count,
	const struct nbdriver_route_contact *contacts, unsigned int slots,
	unsigned int physical_slots, unsigned int axes, unsigned int keys,
	unsigned int legacy,
	bool capture)
{
	unsigned int i, j, n = 0, live = 0;
	int primary = -1;
	bool fallback_down = false;
    /* Emit a complete final MOVE on the SAME identity before its physical
     * UP (or slot reuse). No new DOWN and no sleeping under the input lock. */
    if (route->override_active && route->release_aim && !route->release_done) {
        int selected = route->override_slot;
        if (selected >= 0 && selected < (int)physical_slots &&
            route->sent[selected].value[0] == route->override_id &&
            contacts[selected].value[0] != route->override_id) {
            if (contacts[selected].value[0] < 0 && route->now_ns <= route->release_expires_ns &&
                route->owner[selected] == NBDRIVER_ROUTE_SYSTEM) {
                nbdriver_route_emit(route, &n, EV_ABS, ABS_MT_SLOT, selected);
                nbdriver_route_emit(route, &n, EV_ABS, ABS_MT_POSITION_X, route->release_x);
                nbdriver_route_emit(route, &n, EV_ABS, ABS_MT_POSITION_Y, route->release_y);
                route->sent[selected].value[1] = route->release_x;
                route->sent[selected].value[2] = route->release_y;
                route->slot = selected;
                nbdriver_route_emit(route, &n, EV_SYN, SYN_REPORT, 0);
                ++route->release_frames;
            }
            route->release_done = true;
        }
    }
	/* Caller proves count <= INPUT_MAX and slots <= ROUTE_SLOTS. Each slot
	 * adds at most SLOT + UP + fourteen axes; keys + legacy axes + SYN fit. */
	for (i = 0; i < count; ++i) {
		const struct input_value *v = &input[i];
		bool touch_key = false;
		for (j = 0; j < sizeof(nbdriver_route_keys) / sizeof(nbdriver_route_keys[0]); ++j)
			if (v->type == EV_KEY && v->code == nbdriver_route_keys[j])
				touch_key = true;
		if (touch_key || (v->type == EV_SYN && v->code == SYN_REPORT))
			continue;
		if (v->type == EV_ABS && (v->code == ABS_MT_SLOT ||
		    (v->code >= ABS_MT_FIRST && v->code <= ABS_MT_LAST) ||
		    v->code == ABS_X || v->code == ABS_Y ||
		    v->code == ABS_PRESSURE || v->code == ABS_TOOL_WIDTH))
			continue;
		route->output[n++] = *v;
	}
	for (i = 0; i < slots; ++i) {
		const struct nbdriver_route_contact *c = &contacts[i];
		int id = c->value[0];
		if (route->identity[i] != id) {
			route->identity[i] = id;
			route->born_x[i] = c->value[1];
			route->born_y[i] = c->value[2];
			route->contact_epoch[i] = route->epoch;
			route->owner[i] = id >= 0 && i < physical_slots && capture &&
				nbdriver_route_inside(route, c->value[1], c->value[2]) ?
				NBDRIVER_ROUTE_UI : NBDRIVER_ROUTE_SYSTEM;
		}
	}
	if (route->override_active) {
		const struct nbdriver_touch_capture_rect *r = &route->override_region;
		int selected = route->override_slot;
		bool was_physical = selected >= 0;
		/* Never inherit a reused slot or a contact captured by the menu. */
		if (selected < 0 || selected >= (int)physical_slots ||
		    contacts[selected].value[0] != route->override_id ||
		    route->owner[selected] != NBDRIVER_ROUTE_SYSTEM)
			selected = -1;
		if (selected < 0 && !route->release_done) {
			for (i = 0; i < physical_slots; ++i) {
				if (contacts[i].value[0] < 0 || route->owner[i] != NBDRIVER_ROUTE_SYSTEM ||
				    route->born_x[i] < r->left || route->born_x[i] >= r->right ||
				    route->born_y[i] < r->top || route->born_y[i] >= r->bottom)
					continue;
				selected = (int)i;
				break;
			}
		}
		route->override_slot = selected;
		route->override_id = selected >= 0 ? contacts[selected].value[0] : -1;
		fallback_down = !route->release_aim && was_physical && selected < 0;
	}
	for (i = 0; i < slots; ++i) {
		int id = contacts[i].value[0];
		bool replaced = route->override_active && (route->override_slot >= 0 || route->release_aim) &&
			i == physical_slots + route->override_virtual;
		if (!replaced && id >= 0 && (i >= physical_slots || route->owner[i] == NBDRIVER_ROUTE_SYSTEM)) {
			++live;
			if (primary < 0)
				primary = (int)i;
		}
	}
	/* BTN_TOUCH precedes contact axes, as required by legacy input handlers. */
	for (j = 0; j < sizeof(nbdriver_route_keys) / sizeof(nbdriver_route_keys[0]); ++j) {
		bool down = j == 0 ? live > 0 : j == 5 ? live >= 5 : live == j;
		if ((keys & (1U << j)) && !!(route->sent_keys & (1U << j)) != down) {
			nbdriver_route_emit(route, &n, EV_KEY, nbdriver_route_keys[j], down);
			if (down)
				route->sent_keys |= 1U << j;
			else
				route->sent_keys &= ~(1U << j);
		}
	}
	for (i = 0; i < slots; ++i) {
		const struct nbdriver_route_contact *c = &contacts[i];
		struct nbdriver_route_contact overridden;
		struct nbdriver_route_contact *old = &route->sent[i];
		int id = c->value[0];
		bool visible = id >= 0 && (i >= physical_slots ||
			route->owner[i] == NBDRIVER_ROUTE_SYSTEM);
		if (route->override_active && (route->override_slot >= 0 || route->release_aim)) {
			if (i == physical_slots + route->override_virtual)
				visible = false;
			if (i == (unsigned int)route->override_slot && !route->release_passthrough) {
				overridden = *c;
				overridden.value[1] = route->override_x;
				overridden.value[2] = route->override_y;
				c = &overridden;
			}
		}
		if (fallback_down && i == physical_slots + route->override_virtual) {
			/* A floating joystick needs a new DOWN at the wheel anchor,
			 * then the next MOVE at the requested escape coordinate. */
			overridden = *c;
			overridden.value[1] = route->override_anchor_x;
			overridden.value[2] = route->override_anchor_y;
			c = &overridden;
		}
		if (old->value[0] >= 0 && (!visible || old->value[0] != id)) {
			if (route->slot != (int)i) {
				nbdriver_route_emit(route, &n, EV_ABS, ABS_MT_SLOT, i);
				route->slot = (int)i;
			}
			nbdriver_route_emit(route, &n, EV_ABS, ABS_MT_TRACKING_ID, -1);
			old->value[0] = -1;
		}
		if (!visible)
			continue;
		for (j = 0; j < NBDRIVER_ROUTE_AXES; ++j) {
			if (!(axes & (1U << j)) ||
			    (old->value[0] == id && old->value[j] == c->value[j]))
				continue;
			if (route->slot != (int)i) {
				nbdriver_route_emit(route, &n, EV_ABS, ABS_MT_SLOT, i);
				route->slot = (int)i;
			}
			nbdriver_route_emit(route, &n, EV_ABS, nbdriver_route_axes[j], c->value[j]);
		}
		*old = *c;
	}
	/* Preserve the legacy pointer emulation for the first visible finger. */
	if (primary >= 0) {
		static const unsigned short codes[] = {ABS_X, ABS_Y, ABS_PRESSURE, ABS_TOOL_WIDTH};
		static const unsigned int attributes[] = {1, 2, 3, 6};
		for (j = 0; j < 4; ++j) {
			int value = route->sent[primary].value[attributes[j]];
			if ((legacy & (1U << j)) && value != route->sent_legacy[j]) {
				nbdriver_route_emit(route, &n, EV_ABS, codes[j], value);
				route->sent_legacy[j] = value;
			}
		}
	}
	if (n)
		nbdriver_route_emit(route, &n, EV_SYN, SYN_REPORT, 0);
	return n;
}
#endif
