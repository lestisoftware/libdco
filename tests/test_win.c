// SPDX-License-Identifier: MPL-2.0
/*
 * Smoke test for the Windows backend, against the installed ovpn-dco-win
 * driver.  Opens the default adapter, checks the wait handle, then opens
 * two owned UDP sockets and sends a control packet from one to the other
 * over loopback: it must come back through the wait handle, as control_rx
 * on the second socket, with its payload and source port.
 *
 * Exit 77 (skipped) without the driver or without the multisocket ioctls.
 */

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "libdco.h"

#define SKIP 77
#define PORT_A 41194
#define PORT_B 41195

static ldco_socket_t *got_sock;
static uint8_t got_pkt[64];
static size_t got_len;
static int got_port;
static int got_count;
static int got_nested; /* ldco_process_events() from the callback */
static ldco_context_t *the_dco;

static void on_control_rx(ldco_socket_t *sock, const uint8_t *pkt, size_t len,
			  const struct sockaddr *src, socklen_t srclen,
			  void *user_data)
{
	(void)srclen, (void)user_data;
	got_nested = ldco_process_events(the_dco);
	got_count++;
	got_sock = sock;
	got_len = len < sizeof(got_pkt) ? len : sizeof(got_pkt);
	memcpy(got_pkt, pkt, got_len);
	if (src->sa_family == AF_INET)
		got_port = ntohs(((const struct sockaddr_in *)src)->sin_port);
	else if (src->sa_family == AF_INET6)
		got_port = ntohs(((const struct sockaddr_in6 *)src)->sin6_port);
}

#define CHECK(cond)                                                    \
	do {                                                           \
		if (!(cond)) {                                         \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__,  \
				__LINE__, #cond);                      \
			return 1;                                      \
		}                                                      \
	} while (0)

int main(void)
{
	struct ldco_callbacks cbs = { .control_rx = on_control_rx };
	/* P_CONTROL_HARD_RESET_CLIENT_V2-ish: opcode 7, key id 0 */
	const uint8_t pkt[] = { 7 << 3, 1, 2, 3, 4, 5, 6, 7, 8 };
	ldco_context_t *dco;
	ldco_socket_t *a, *b;
	HANDLE h;

	printf("driver version: %s\n", ldco_get_version());
	if (!ldco_is_available()) {
		printf("SKIP: no ovpn-dco-win driver\n");
		return SKIP;
	}

	dco = the_dco = ldco_new(NULL, LDCO_MODE_P2P, &cbs, NULL);
	if (!dco) {
		printf("SKIP: cannot open the adapter: %s\n", strerror(errno));
		return SKIP;
	}

	h = ldco_get_wait_handle(dco);
	CHECK(h != NULL);
	CHECK(ldco_get_fd(dco) == -1);
	CHECK(ldco_is_userspace(dco) == 0);
	/* Nothing pending: the handle stays clear, processing is a no-op */
	CHECK(WaitForSingleObject(h, 100) == WAIT_TIMEOUT);
	CHECK(ldco_process_events(dco) == 0);
	printf("ok: device open, read and notify posted\n");

	a = ldco_udp_open(dco, PORT_A, 0);
	if (!a) {
		printf("SKIP: MP_START_VPN_V3 refused (errno %d): driver without "
		       "multisocket\n",
		       errno);
		ldco_free(dco);
		return SKIP;
	}
	b = ldco_udp_open(dco, PORT_B, 0);
	CHECK(b != NULL && b != a);
	CHECK(ldco_socket_family(a) == AF_INET6 ||
	      ldco_socket_family(a) == AF_INET);
	{
		struct sockaddr_storage ss;
		socklen_t sl = sizeof(ss);

		CHECK(ldco_socket_local(b, (struct sockaddr *)&ss, &sl) == 0);
		CHECK(ss.ss_family == ldco_socket_family(b));
		CHECK(((struct sockaddr_in *)&ss)->sin_port == htons(PORT_B));
	}
	printf("ok: two sockets, family %d\n", ldco_socket_family(b));

	struct sockaddr_in dst = { .sin_family = AF_INET,
				   .sin_port = htons(PORT_B) };
	dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	CHECK(ldco_socket_send(dco, a, pkt, sizeof(pkt),
			       (struct sockaddr *)&dst, sizeof(dst)) == 0);

	for (int i = 0; i < 20 && !got_count; i++) {
		if (WaitForSingleObject(h, 100) == WAIT_OBJECT_0)
			CHECK(ldco_process_events(dco) == 0);
	}
	CHECK(got_count == 1);
	CHECK(got_nested == -EBUSY);
	CHECK(got_sock == b);
	CHECK(got_len == sizeof(pkt) && !memcmp(got_pkt, pkt, sizeof(pkt)));
	CHECK(got_port == PORT_A);
	printf("ok: control packet looped back to the second socket\n");

	/* A closed socket's packets are dropped */
	CHECK(ldco_socket_close(dco, b) == 0);
	CHECK(ldco_socket_close(dco, b) == -EBADF);
	CHECK(ldco_socket_send(dco, b, pkt, sizeof(pkt),
			       (struct sockaddr *)&dst, sizeof(dst)) == -EBADF);
	got_count = 0;
	CHECK(ldco_socket_send(dco, a, pkt, sizeof(pkt),
			       (struct sockaddr *)&dst, sizeof(dst)) == 0);
	for (int i = 0; i < 5; i++) {
		if (WaitForSingleObject(h, 100) == WAIT_OBJECT_0)
			CHECK(ldco_process_events(dco) == 0);
	}
	CHECK(got_count == 0);
	printf("ok: closed socket gets nothing\n");

	/* The driver's socket ids run out, closed sockets included: EMFILE */
	int more = 0;

	while (more < LDCO_MAX_SOCKETS && ldco_udp_open(dco, 0, 0))
		more++;
	CHECK(more < LDCO_MAX_SOCKETS && errno == EMFILE);
	printf("ok: EMFILE after %d more sockets\n", more);

	ldco_free(dco);
	printf("PASS\n");
	return 0;
}
