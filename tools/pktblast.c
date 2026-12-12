// SPDX-License-Identifier: GPL-2.0+
/*
 * pktblast: send raw frames on one netdev as fast as the CPU allows, for a fixed time (#203 CPU packet-path budget).
 * Usage: pktblast IF SIZE MS [bc|mc]   (bc: destination ff:ff:ff:ff:ff:ff, mc: 01:00:5e:00:00:01 unknown multicast; for storm-control tests)
 * - Frames: SIZE bytes (60..1514, no FCS), dst 02:00:00:00:02:03 (unknown unicast), EtherType 0x88b5 (IEEE local
 *   experimental): a receiving port with no handler drops it right after the driver, so RX cost ~ driver + netif_receive.
 * - AF_PACKET + PACKET_QDISC_BYPASS: TX cost ~ syscall + driver xmit. Busy ring (ENOBUFS/EAGAIN) is counted and retried.
 * Output: "tx IF size N sent S busy B ms T pps P mbps M" (Mb/s of frame bytes, no preamble/IFG/FCS).
 */
#include <errno.h>
#include <linux/if_packet.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static double now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

int main(int argc, char **argv)
{
	unsigned char f[1514] = { 0x02, 0, 0, 0, 0x02, 0x03 };
	struct sockaddr_ll sa = { .sll_family = AF_PACKET, .sll_halen = 6 };
	struct ifreq ifr = { 0 };
	long sent = 0, busy = 0;
	int s, one = 1, size;
	double t0, t, ms;

	if (argc < 4 || argc > 5 || (size = atoi(argv[2])) < 60 || size > 1514) {
		fprintf(stderr, "usage: pktblast IF SIZE(60..1514) MS [bc|mc]\n");
		return 2;
	}
	ms = atof(argv[3]);
	s = socket(AF_PACKET, SOCK_RAW, 0);
	if (s < 0) {
		perror("socket");
		return 1;
	}
	setsockopt(s, SOL_PACKET, PACKET_QDISC_BYPASS, &one, sizeof(one));
	snprintf(ifr.ifr_name, IFNAMSIZ, "%s", argv[1]);
	if (ioctl(s, SIOCGIFHWADDR, &ifr) < 0) {
		perror("SIOCGIFHWADDR");
		return 1;
	}
	if (argc == 5 && !strcmp(argv[4], "bc"))
		memset(f, 0xff, 6);
	else if (argc == 5 && !strcmp(argv[4], "mc"))
		memcpy(f, "\x01\x00\x5e\x00\x00\x01", 6);
	memcpy(f + 6, ifr.ifr_hwaddr.sa_data, 6);
	f[12] = 0x88;
	f[13] = 0xb5;
	sa.sll_ifindex = if_nametoindex(argv[1]);
	memcpy(sa.sll_addr, f, 6);
	t0 = now_ms();
	do {
		for (int i = 0; i < 64; i++) {
			if (sendto(s, f, size, 0, (struct sockaddr *)&sa, sizeof(sa)) == size)
				sent++;
			else if (errno == ENOBUFS || errno == EAGAIN)
				busy++;
			else {
				perror("sendto");
				return 1;
			}
		}
		t = now_ms() - t0;
	} while (t < ms);
	printf("tx %s size %d sent %ld busy %ld ms %.0f pps %.0f mbps %.1f\n", argv[1], size, sent, busy, t,
	       sent * 1e3 / t, sent * size * 8 / t / 1e3);
	return 0;
}
