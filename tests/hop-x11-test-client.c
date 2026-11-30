/*
 * hop-x11-test-client - the X11 program test-hop moves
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
 * hop-x11-test-client --out FILE
 *
 * A plain Xlib window, 320x240, filled with TEST_COLOR (the same
 * colour as hop-test-client, so test-hop's pixel check is shared),
 * class "hop-x11-test".  Writes "pid N" and then every character it is
 * typed to FILE.  Exits when its window is closed or its display goes.
 */

#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* the colour test-hop looks for */
#define TEST_COLOR (0x3366ccUL)

int
main(
	int    argc,
	char **argv
){
	const char *out_path;
	Display *dpy;
	Window win;
	XClassHint *hint;
	Atom wm_delete;
	FILE *out;
	int i;

	/* --out FILE */
	out_path = NULL;
	for (i = 1; i + 1 < argc; i++)
		if (strcmp(argv[i], "--out") == 0)
			out_path = argv[i + 1];
	if (out_path == NULL) {
		fprintf(stderr, "usage: hop-x11-test-client --out FILE\n");
		return 2;
	}
	out = fopen(out_path, "w");
	if (out == NULL) {
		perror(out_path);
		return 1;
	}

	dpy = XOpenDisplay(NULL);
	if (dpy == NULL) {
		fprintf(stderr, "hop-x11-test-client: cannot open display %s\n",
		        getenv("DISPLAY") != NULL ? getenv("DISPLAY") : "(unset)");
		return 1;
	}

	/* a window that is all one colour, with the class test-hop finds */
	win = XCreateSimpleWindow(dpy, DefaultRootWindow(dpy), 0, 0, 320, 240,
	                          0, 0, TEST_COLOR);
	XStoreName(dpy, win, "hop-x11-test");
	hint = XAllocClassHint();
	hint->res_name = (char *)"hop-x11-test";
	hint->res_class = (char *)"hop-x11-test";
	XSetClassHint(dpy, win, hint);
	XFree(hint);
	wm_delete = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
	XSetWMProtocols(dpy, win, &wm_delete, 1);
	XSelectInput(dpy, win, KeyPressMask | ExposureMask | StructureNotifyMask);
	XMapWindow(dpy, win);
	XFlush(dpy);

	fprintf(out, "pid %d\n", (int)getpid());
	fflush(out);

	/* typed characters, as they arrive */
	for (;;) {
		XEvent ev;

		XNextEvent(dpy, &ev);
		if (ev.type == KeyPress) {
			char buf[16];
			KeySym sym;
			int n;

			n = XLookupString(&ev.xkey, buf, (int)sizeof(buf), &sym, NULL);
			if (n > 0) {
				if (buf[0] == '\r')
					buf[0] = '\n';
				fwrite(buf, 1, (size_t)n, out);
				fflush(out);
			}
		} else if (ev.type == ClientMessage
		           && (Atom)ev.xclient.data.l[0] == wm_delete)
			break;
		else if (ev.type == DestroyNotify)
			break;
	}
	XCloseDisplay(dpy);
	fclose(out);
	return 0;
}
