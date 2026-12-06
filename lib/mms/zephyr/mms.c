/*
 * MMS server on Zephyr sockets: one thread polls the TCP listener and the
 * client sockets, below every CAN protocol's priority, and drives the core.
 * A socket that does not take a TPKT within SEND_WAIT_MS closes: a client that
 * stops reading holds the other up that long, once. The wait is kept here: a
 * blocking send waits CONFIG_NET_SOCKET_MAX_SEND_WAIT, 10 s, unless
 * CONFIG_NET_CONTEXT_SNDTIMEO is built in and SO_SNDTIMEO set. TCP keepalive
 * probes a silent client every 5 s and closes one that does not answer three
 * probes a second apart. zelos_mms_poke() and zelos_mms_clock() are served
 * within POLL_MS.
 */

#include <zelos/eth.h>
#include <zelos/mms.h>
#include <zelos/reboot.h>

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/socket.h>
#include <zephyr/random/random.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>

LOG_MODULE_REGISTER(zelos_mms, LOG_LEVEL_INF);

/* The core's deepest path holds about 1.5 KB; the socket calls go below it. */
#define STACK_SIZE 4096
/* With the rest of the network stack (snippets/ethernet), below UDS on CAN (6). */
#define PRIORITY 7
/* Poll at least this often: a poke, the link. */
#define POLL_MS 10
#define SEND_WAIT_MS 500
#define SEND_RETRY_MS 2
/* Keepalive: probes after KEEP_IDLE_S of silence, KEEP_COUNT of them a second apart. */
#define KEEP_IDLE_S 5
#define KEEP_INTERVAL_S 1
#define KEEP_COUNT 3
/* Before a reboot: the FINs, acknowledged on a LAN. */
#define RESET_DRAIN_MS 100
/* Listener and client sockets: CONFIG_ZVFS_POLL_MAX at least. */
#define FDS (1 + ZELOS_MMS_SOCKETS)
BUILD_ASSERT(CONFIG_ZVFS_POLL_MAX >= FDS, "one poll() takes every MMS socket");

static struct zelos_mms_core core;
static int fd[ZELOS_MMS_SOCKETS] = {[0 ... ZELOS_MMS_SOCKETS - 1] = -1};
static uint8_t rx[512];
static atomic_t poked;
/* Set by the reboot hook: the MMS thread touches no socket after. */
static atomic_t rebooting;

/* The clock as zelos_mms_clock() gave it, for the MMS thread to hand the core. */
static struct k_spinlock clock_lock;
static int64_t clock_ahead;
static uint8_t clock_quality = ZELOS_MMS_NO_CLOCK;
static atomic_t clock_new;

void zelos_mms_poke(void)
{
	atomic_set(&poked, 1);
}

void zelos_mms_clock(int64_t utc_ms, uint8_t quality)
{
	const int64_t ahead = utc_ms - k_uptime_get();
	const k_spinlock_key_t key = k_spin_lock(&clock_lock);

	clock_ahead = ahead;
	clock_quality = quality;
	k_spin_unlock(&clock_lock, key);
	atomic_set(&clock_new, 1);
}

static int64_t clock_get(uint8_t *quality)
{
	const k_spinlock_key_t key = k_spin_lock(&clock_lock);
	const int64_t ahead = clock_ahead;

	*quality = clock_quality;
	k_spin_unlock(&clock_lock, key);
	return ahead;
}

uint8_t zelos_mms_routine(const uint8_t *option, uint8_t *result)
{
	const int64_t utc_ms = (int64_t)sys_get_be48(&option[1]);

	/* No time: time since boot. */
	zelos_mms_clock(utc_ms != 0 ? utc_ms : k_uptime_get(), option[0]);
	sys_put_be48((uint64_t)(k_uptime_get() + clock_get(&result[0])), &result[1]);
	return ZELOS_MMS_ROUTINE_OPTION;
}

static bool send_all(void *ctx, int s, const uint8_t *data, size_t len)
{
	ARG_UNUSED(ctx);

	const k_timepoint_t end = sys_timepoint_calc(K_MSEC(SEND_WAIT_MS));

	while (len > 0) {
		ssize_t n = zsock_send(fd[s], data, len, ZSOCK_MSG_DONTWAIT);

		if (n > 0) {
			data += n;
			len -= n;
			continue;
		}
		if ((errno != EAGAIN && errno != ENOBUFS && errno != ENOMEM) ||
		    sys_timepoint_expired(end)) {
			LOG_WRN("client socket %d: send failed (%d), closing", s, errno);
			return false;
		}
		/* Its window or the transmit buffers are full: the TCP threads run meanwhile. */
		k_msleep(SEND_RETRY_MS);
	}
	return true;
}

static void close_socket(void *ctx, int s)
{
	ARG_UNUSED(ctx);

	LOG_INF("client socket %d closed", s);
	zsock_close(fd[s]);
	fd[s] = -1;
}

static const struct zelos_mms_ops ops = {
	.send = send_all,
	.close = close_socket,
};

static int open_listener(void)
{
	struct net_sockaddr_in addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(ZELOS_MMS_PORT),
	};
	int s = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);

	if (s < 0 || zsock_bind(s, (struct net_sockaddr *)&addr, sizeof(addr)) < 0 ||
	    zsock_listen(s, ZELOS_MMS_SOCKETS) < 0) {
		LOG_ERR("TCP %d: %d", ZELOS_MMS_PORT, errno);
		if (s >= 0) {
			zsock_close(s);
		}
		return -1;
	}
	return s;
}

static void accept_one(int listener)
{
	const int one = 1;
	const int idle = KEEP_IDLE_S;
	const int interval = KEEP_INTERVAL_S;
	const int count = KEEP_COUNT;
	struct net_sockaddr_in from = {0};
	net_socklen_t from_len = sizeof(from);
	int c = zsock_accept(listener, (struct net_sockaddr *)&from, &from_len);
	int s;

	if (c < 0) {
		return;
	}
	/* The address is Owner, and who a held buffered block is kept for. */
	s = zelos_mms_core_accept(&core, (const uint8_t *)&from.sin_addr, sizeof(from.sin_addr),
				  k_uptime_get());
	if (s < 0) {
		/* Every socket taken, the refusing one too. */
		zsock_close(c);
		return;
	}
	(void)zsock_setsockopt(c, NET_IPPROTO_TCP, ZSOCK_TCP_NODELAY, &one, sizeof(one));
	if (zsock_setsockopt(c, ZSOCK_SOL_SOCKET, ZSOCK_SO_KEEPALIVE, &one, sizeof(one)) < 0 ||
	    zsock_setsockopt(c, NET_IPPROTO_TCP, ZSOCK_TCP_KEEPIDLE, &idle, sizeof(idle)) < 0 ||
	    zsock_setsockopt(c, NET_IPPROTO_TCP, ZSOCK_TCP_KEEPINTVL, &interval,
			     sizeof(interval)) < 0 ||
	    zsock_setsockopt(c, NET_IPPROTO_TCP, ZSOCK_TCP_KEEPCNT, &count, sizeof(count)) < 0) {
		LOG_WRN("client socket %d: no keepalive (%d)", s, errno);
	}
	fd[s] = c;
}

static void receive(int s)
{
	ssize_t n = zsock_recv(fd[s], rx, sizeof(rx), ZSOCK_MSG_DONTWAIT);

	if (n > 0) {
		zelos_mms_core_receive(&core, s, rx, n, k_uptime_get());
	} else if (n == 0 || errno != EAGAIN) {
		zelos_mms_core_close(&core, s, k_uptime_get());
	}
}

static void run(void *p1, void *p2, void *p3)
{
	struct zsock_pollfd fds[FDS];
	bool up = false;
	int listener = -1;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (;;) {
		int64_t now = k_uptime_get();
		const bool was_up = up;
		int64_t next;
		int ready;

		if (atomic_get(&rebooting)) {
			k_sleep(K_FOREVER);
		}
		if (atomic_clear(&clock_new)) {
			uint8_t quality;
			const int64_t ahead = clock_get(&quality);

			zelos_mms_core_clock(&core, ahead, quality);
		}
		up = zelos_eth_ipv4_usable(zelos_eth_ipv4());
		if (up && listener < 0) {
			listener = open_listener();
		} else if (!up && was_up) {
			/* The link went: every client with it. Buffered blocks keep filling. */
			for (int s = 0; s < ZELOS_MMS_SOCKETS; s++) {
				zelos_mms_core_close(&core, s, now);
			}
		}
		next = atomic_clear(&poked) ? zelos_mms_core_poke(&core, now)
					    : zelos_mms_core_tick(&core, now);
		if (listener < 0) {
			k_msleep(POLL_MS);
			continue;
		}
		if (next <= now) {
			/* More to send at once: the TCP threads at this priority first. */
			k_yield();
		}

		fds[0] = (struct zsock_pollfd){.fd = listener, .events = ZSOCK_POLLIN};
		for (int s = 0; s < ZELOS_MMS_SOCKETS; s++) {
			fds[1 + s] = (struct zsock_pollfd){.fd = fd[s], .events = ZSOCK_POLLIN};
		}
		ready = zsock_poll(fds, FDS, (int)CLAMP(next - now, 0, POLL_MS));
		if (ready < 0) {
			/* Never spin on a failing poll. */
			LOG_ERR("poll: %d", errno);
			k_msleep(POLL_MS);
		}
		if (ready <= 0 || atomic_get(&rebooting)) {
			continue;
		}
		if (fds[0].revents & ZSOCK_POLLIN) {
			accept_one(listener);
		}
		for (int s = 0; s < ZELOS_MMS_SOCKETS; s++) {
			if (fd[s] >= 0 && fds[1 + s].fd == fd[s] && fds[1 + s].revents != 0) {
				receive(s);
			}
		}
	}
}

K_THREAD_DEFINE(mms_tid, STACK_SIZE, run, NULL, NULL, NULL, PRIORITY, 0, SYS_FOREVER_MS);

/* zelos_reboot()'s hook, in the rebooting thread: every client learns of it at once (FIN). */
static void close_clients(void)
{
	bool closed = false;

	/* The MMS thread leaves the sockets alone from here (run()). */
	atomic_set(&rebooting, 1);
	for (int s = 0; s < ZELOS_MMS_SOCKETS; s++) {
		if (fd[s] >= 0) {
			zsock_close(fd[s]);
			fd[s] = -1;
			closed = true;
		}
	}
	if (closed) {
		k_msleep(RESET_DRAIN_MS);
	}
}

int zelos_mms_start(const struct zelos_mms_model *model)
{
	/* A number per boot: an EntryID of an earlier boot is refused, not resumed. */
	int err = zelos_mms_core_init(&core, model, sys_rand32_get(), &ops, NULL);

	if (err != 0) {
		LOG_ERR("model refused: %d", err);
		return err;
	}
	zelos_reboot_on(close_clients);
	k_thread_start(mms_tid);
	LOG_INF("MMS server %s on TCP %d", model->ld, ZELOS_MMS_PORT);
	return 0;
}
