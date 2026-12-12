/*
 * gowl - GObject Wayland Compositor
 * Copyright (C) 2026  Zach Podbielniak
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Affero General Public License for more details.
 *
 * You should have received a copy of the GNU Affero General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

/*
 * The logind client's request bookkeeping.
 *
 * The bus thread posts lock and unlock requests to the compositor
 * thread, which runs them on its next turn.  They used to be OR-ed into
 * a bitmask and run LOCK then UNLOCK, on the claim that the only burst
 * possible was lock-then-unlock.  It is not: `loginctl unlock-session'
 * is independent of a suspend, so an Unlock still pending when a
 * suspend posted its Lock ended with the session unlocked -- and the
 * suspend path, seeing the lock flip up for a moment, let the machine
 * sleep with the desktop open.  The newest request now replaces the
 * older one.
 *
 * And the client is reconfigured without being restarted: setting the
 * inhibitor on a client that is not running records it and returns.
 */

#include <glib.h>
#include "gowl.h"
#include "core/gowl-core-private.h"

#define LOCK   GOWL_LOGIND_REQ_LOCK
#define UNLOCK GOWL_LOGIND_REQ_UNLOCK

static void
test_last_request_wins(void)
{
	guint p;

	/* Unlock, then lock: locked. */
	p = gowl_logind_merge_request(0, UNLOCK);
	p = gowl_logind_merge_request(p, LOCK);
	g_assert_cmpuint(p, ==, LOCK);

	/* Lock, then unlock: unlocked (a lock the session then cancelled). */
	p = gowl_logind_merge_request(0, LOCK);
	p = gowl_logind_merge_request(p, UNLOCK);
	g_assert_cmpuint(p, ==, UNLOCK);

	/* Repeats collapse. */
	p = gowl_logind_merge_request(LOCK, LOCK);
	g_assert_cmpuint(p, ==, LOCK);

	/* Never both pending at once. */
	g_assert_cmpuint(gowl_logind_merge_request(LOCK | UNLOCK, LOCK),
	                 ==, LOCK);
	/* Nothing asked: nothing changes. */
	g_assert_cmpuint(gowl_logind_merge_request(UNLOCK, 0), ==, UNLOCK);
}

/*
 * A client that was never started (logind disabled, as in every test)
 * takes a new inhibitor setting without starting anything and without
 * blocking, as often as it is told.
 */
static void
test_set_inhibit_without_running(void)
{
	GowlCompositor *compositor;
	GowlLogind *logind;

	compositor = gowl_compositor_new();
	logind = gowl_logind_new(compositor);
	gowl_logind_set_inhibit_sleep(logind, FALSE);
	gowl_logind_set_inhibit_sleep(logind, TRUE);
	gowl_logind_set_inhibit_sleep(logind, TRUE);
	g_object_unref(logind);
	g_object_unref(compositor);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);
	g_setenv("GOWL_DISABLE_SYSTEMD", "1", TRUE);

	g_test_add_func("/logind/last-request-wins", test_last_request_wins);
	g_test_add_func("/logind/set-inhibit-without-running",
	                test_set_inhibit_without_running);
	return g_test_run();
}
