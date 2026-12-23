/* dwmstat: event-driven dwm status text (root window name).
 *
 * Sleeps in poll() and only wakes for:
 *   - the minute boundary (clock, battery time estimate, volume resync)
 *     and the half minute (CPU/GPU temperature)
 *   - kernel uevents for power_supply / rfkill / bluetooth (AC plug, battery
 *     status, radio switches, Bluetooth connections)
 *   - rtnetlink link changes (Wi-Fi connect/disconnect)
 *   - SIGUSR1, sent by bl/vol/audio/bt-toggle/powerprofile after they change something
 * It never starts PipeWire or bluetoothd: it only looks at their state.
 * Each wake it also reads a 512x512 corner of the screen and throws it away:
 * see gpucache().
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <linux/filter.h>
#include <linux/genetlink.h>
#include <linux/netlink.h>
#include <linux/nl80211.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

/* Mesa's GPU buffer cache (radeonsi, used by X's glamor) only frees expired
 * buffers when it allocates or frees another one, which an idle X server never
 * does: after a burst of drawing (login, a full-screen read) X kept up to ~35 MiB
 * of buffers it had already freed in system RAM until something drew again.
 * A small screen read makes X free and reallocate a staging buffer, and that
 * releases everything older than half a second. Costs one 1 MiB copy per wake. */
static void
gpucache(Display *dpy)
{
	int s = DefaultScreen(dpy);
	int w = DisplayWidth(dpy, s) < 512 ? DisplayWidth(dpy, s) : 512;
	int h = DisplayHeight(dpy, s) < 512 ? DisplayHeight(dpy, s) : 512;
	XImage *im = XGetImage(dpy, DefaultRootWindow(dpy), 0, 0, w, h, AllPlanes, ZPixmap);

	if (im)
		XDestroyImage(im);
}

/* from bluez lib/hci.h; avoids a bluez-libs build dependency */
#define BTPROTO_HCI   1
#define HCIGETDEVINFO _IOR('H', 211, int)
#define HCI_FLAGS_OFF 16 /* offsetof(struct hci_dev_info, flags) */
#define HCI_UP        (1u << 0)

static int
readstr(const char *path, char *buf, size_t n)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t r;

	if (fd < 0)
		return -1;
	r = read(fd, buf, n - 1);
	close(fd);
	if (r < 0)
		return -1;
	while (r > 0 && buf[r - 1] == '\n')
		r--;
	buf[r] = '\0';
	return 0;
}

static long
readnum(const char *dir, const char *file)
{
	char path[512], buf[32];

	snprintf(path, sizeof(path), "%s/%s", dir, file);
	if (readstr(path, buf, sizeof(buf)) < 0)
		return -1;
	return strtol(buf, NULL, 10);
}

static void
brightness(char *out, size_t n)
{
	DIR *d = opendir("/sys/class/backlight");
	struct dirent *e;
	char dir[300];
	long cur, max;

	*out = '\0';
	if (!d)
		return;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.')
			continue;
		snprintf(dir, sizeof(dir), "/sys/class/backlight/%s", e->d_name);
		max = readnum(dir, "max_brightness");
		cur = readnum(dir, "brightness");
		if (max > 0 && cur >= 0) {
			snprintf(out, n, "󰃠 %ld%%", (cur * 100 + max / 2) / max);
			break;
		}
	}
	closedir(d);
}

/* PipeWire is up if its socket accepts a connection (a stale socket file
 * from a killed daemon refuses). Never launches anything. */
static int
pipewire_up(void)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	const char *rt = getenv("XDG_RUNTIME_DIR");
	int s, ok;

	snprintf(a.sun_path, sizeof(a.sun_path), "%s/pipewire-0", rt ? rt : "/tmp");
	if ((s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0)
		return 0;
	ok = connect(s, (struct sockaddr *)&a, sizeof(a)) == 0;
	close(s);
	return ok;
}

static void
volume(char *out, size_t n)
{
	struct pollfd pfd;
	sigset_t none;
	char buf[128];
	size_t len = 0;
	ssize_t r;
	float v;
	pid_t pid;
	int p[2], fd;

	if (!pipewire_up()) {
		snprintf(out, n, "󰖁 off");
		return;
	}
	if (pipe2(p, O_CLOEXEC) < 0 || (pid = fork()) < 0) {
		snprintf(out, n, "󰖁 ?");
		return;
	}
	if (pid == 0) {
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
		dup2(p[1], 1);
		if ((fd = open("/dev/null", O_RDWR)) >= 0) {
			dup2(fd, 0);
			dup2(fd, 2);
		}
		execlp("wpctl", "wpctl", "get-volume", "@DEFAULT_AUDIO_SINK@", (char *)NULL);
		_exit(127);
	}
	close(p[1]);
	pfd.fd = p[0];
	pfd.events = POLLIN;
	while (len < sizeof(buf) - 1 && poll(&pfd, 1, 1000) > 0) {
		if ((r = read(p[0], buf + len, sizeof(buf) - 1 - len)) <= 0)
			break;
		len += r;
	}
	buf[len] = '\0';
	close(p[0]);
	kill(pid, SIGKILL); /* no-op if it already exited; stops a hung wpctl */
	waitpid(pid, NULL, 0);

	if (sscanf(buf, "Volume: %f", &v) == 1) {
		int pct = (int)(v * 100 + 0.5);
		/* muted, low, medium, high speaker */
		const char *icon = strstr(buf, "MUTED") ? "󰝟" : pct < 34 ? "󰕿" : pct < 67 ? "󰖀" : "󰕾";
		snprintf(out, n, "%s %d%%", icon, pct);
	} else {
		snprintf(out, n, "󰖁 ?");
	}
}

static void
bluetooth(char *out, size_t n)
{
	unsigned char info[128] = { 0 }; /* struct hci_dev_info, dev_id 0 */
	struct dirent *e;
	uint32_t flags = 0;
	int s, conns = 0;
	DIR *d;

	/* bt-toggle unloads the stack when Bluetooth is off; socket(AF_BLUETOOTH) would then make
	 * the kernel spawn modprobe for net-pf-31 on every refresh (blacklisted, so it only wastes time) */
	if (access("/sys/module/bluetooth", F_OK)) {
		snprintf(out, n, "󰂲 off");
		return;
	}
	if ((s = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI)) >= 0) {
		if (ioctl(s, HCIGETDEVINFO, info) == 0)
			memcpy(&flags, info + HCI_FLAGS_OFF, sizeof(flags));
		close(s);
	}
	if (!(flags & HCI_UP)) {
		snprintf(out, n, "󰂲 off");
		return;
	}
	/* each ACL link shows up as /sys/class/bluetooth/hciX:HANDLE */
	if ((d = opendir("/sys/class/bluetooth"))) {
		while ((e = readdir(d)))
			if (strchr(e->d_name, ':'))
				conns++;
		closedir(d);
	}
	if (conns)
		snprintf(out, n, "󰂱 %d", conns);
	else
		snprintf(out, n, "󰂯 on");
}

/* the webcam driver is only loaded while cam-toggle (F12) has it on */
static void
camera(char *out, size_t n)
{
	snprintf(out, n, "%s", access("/sys/module/uvcvideo", F_OK) ? "" : "󰖠 cam");
}

/* walk the netlink attributes in [start, start+rem) */
#define NLA_EACH(a, start, rem) \
	for (a = (struct nlattr *)(start); (rem) >= (int)NLA_HDRLEN && a->nla_len >= NLA_HDRLEN && \
	     a->nla_len <= (rem); (rem) -= NLA_ALIGN(a->nla_len), a = (struct nlattr *)((char *)a + NLA_ALIGN(a->nla_len)))

/* Signal of the access point we are associated with, in dBm, straight from nl80211 (the kernel has
 * no wireless extensions, so there is no /proc/net/wireless). Returns 1 if unknown. No fork. */
static int
wifi_dbm(const char *ifc)
{
	static int fam = -1;
	struct { struct nlmsghdr n; struct genlmsghdr g; char buf[64]; } req;
	struct sockaddr_nl sa = { .nl_family = AF_NETLINK };
	struct timeval tv = { 1, 0 };
	char resp[8192];
	struct nlattr *a, *b;
	struct nlmsghdr *h;
	unsigned int idx = if_nametoindex(ifc);
	int s, len, rem, rem2, dbm = 1, avg = 1, done = 0;

	if (!idx || (s = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC)) < 0)
		return 1;
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	if (fam < 0) { /* resolve the nl80211 family id once */
		memset(&req, 0, sizeof(req));
		req.n.nlmsg_type = GENL_ID_CTRL;
		req.n.nlmsg_flags = NLM_F_REQUEST;
		req.g.cmd = CTRL_CMD_GETFAMILY;
		req.g.version = 1;
		a = (struct nlattr *)req.buf;
		a->nla_type = CTRL_ATTR_FAMILY_NAME;
		a->nla_len = NLA_HDRLEN + sizeof("nl80211");
		memcpy((char *)a + NLA_HDRLEN, "nl80211", sizeof("nl80211"));
		req.n.nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN + NLA_ALIGN(a->nla_len));
		if (sendto(s, &req, req.n.nlmsg_len, 0, (struct sockaddr *)&sa, sizeof(sa)) < 0 ||
		    (len = recv(s, resp, sizeof(resp), 0)) <= 0)
			goto out;
		h = (struct nlmsghdr *)resp;
		if (!NLMSG_OK(h, len) || h->nlmsg_type == NLMSG_ERROR)
			goto out;
		rem = h->nlmsg_len - NLMSG_LENGTH(GENL_HDRLEN);
		NLA_EACH(a, (char *)NLMSG_DATA(h) + GENL_HDRLEN, rem)
			if ((a->nla_type & NLA_TYPE_MASK) == CTRL_ATTR_FAMILY_ID)
				fam = *(uint16_t *)((char *)a + NLA_HDRLEN);
		if (fam < 0)
			goto out;
	}
	memset(&req, 0, sizeof(req));
	req.n.nlmsg_type = fam;
	req.n.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	req.g.cmd = NL80211_CMD_GET_STATION;
	a = (struct nlattr *)req.buf;
	a->nla_type = NL80211_ATTR_IFINDEX;
	a->nla_len = NLA_HDRLEN + sizeof(idx);
	memcpy((char *)a + NLA_HDRLEN, &idx, sizeof(idx));
	req.n.nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN + NLA_ALIGN(a->nla_len));
	if (sendto(s, &req, req.n.nlmsg_len, 0, (struct sockaddr *)&sa, sizeof(sa)) < 0)
		goto out;
	while (!done && (len = recv(s, resp, sizeof(resp), 0)) > 0) {
		for (h = (struct nlmsghdr *)resp; NLMSG_OK(h, len); h = NLMSG_NEXT(h, len)) {
			if (h->nlmsg_type == NLMSG_DONE || h->nlmsg_type == NLMSG_ERROR) {
				done = 1;
				break;
			}
			rem = h->nlmsg_len - NLMSG_LENGTH(GENL_HDRLEN);
			NLA_EACH(a, (char *)NLMSG_DATA(h) + GENL_HDRLEN, rem) {
				if ((a->nla_type & NLA_TYPE_MASK) != NL80211_ATTR_STA_INFO)
					continue;
				rem2 = a->nla_len - NLA_HDRLEN;
				NLA_EACH(b, (char *)a + NLA_HDRLEN, rem2) {
					int8_t v = *(int8_t *)((char *)b + NLA_HDRLEN);
					if ((b->nla_type & NLA_TYPE_MASK) == NL80211_STA_INFO_SIGNAL)
						dbm = v;
					else if ((b->nla_type & NLA_TYPE_MASK) == NL80211_STA_INFO_SIGNAL_AVG)
						avg = v;
				}
			}
		}
	}
out:
	close(s);
	return avg <= 0 ? avg : dbm;
}

static void
wifi(char *out, size_t n)
{
	DIR *d = opendir("/sys/class/net");
	struct dirent *e;
	char path[300], state[16], ifc[32] = "";
	int up = 0, pct, dbm;

	while (d && (e = readdir(d))) {
		snprintf(path, sizeof(path), "/sys/class/net/%s/phy80211", e->d_name);
		if (e->d_name[0] == '.' || access(path, F_OK) < 0)
			continue;
		snprintf(path, sizeof(path), "/sys/class/net/%s/operstate", e->d_name);
		if (readstr(path, state, sizeof(state)) == 0 && !strcmp(state, "up")) {
			up = 1;
			snprintf(ifc, sizeof(ifc), "%.31s", e->d_name);
		}
	}
	if (d)
		closedir(d);
	if (!up) {
		snprintf(out, n, "󰤮 off");
		return;
	}
	if ((dbm = wifi_dbm(ifc)) > 0) {
		snprintf(out, n, "󰤨 on");
		return;
	}
	/* -50 dBm or better = 100 %, -100 dBm = 0 % */
	pct = 2 * (dbm + 100);
	pct = pct > 100 ? 100 : pct < 0 ? 0 : pct;
	/* 1-4 bars */
	snprintf(out, n, "%s %d%%", pct >= 75 ? "󰤨" : pct >= 50 ? "󰤥" : pct >= 25 ? "󰤢" : "󰤟", pct);
}

/* A battery that powers the laptop, not a mouse or headset. */
static int
sysbattery(const char *dir)
{
	char path[320], buf[32];

	snprintf(path, sizeof(path), "%s/type", dir);
	if (readstr(path, buf, sizeof(buf)) < 0 || strcmp(buf, "Battery"))
		return 0;
	snprintf(path, sizeof(path), "%s/scope", dir);
	return !(readstr(path, buf, sizeof(buf)) == 0 && !strcmp(buf, "Device"));
}

static void
battery(char *out, size_t n)
{
	DIR *d = opendir("/sys/class/power_supply");
	struct dirent *e;
	char dir[300], path[320], status[32];
	long cap, now, rate, mins;

	*out = '\0';
	while (d && (e = readdir(d))) {
		if (e->d_name[0] == '.')
			continue;
		snprintf(dir, sizeof(dir), "/sys/class/power_supply/%s", e->d_name);
		if (!sysbattery(dir))
			continue;
		snprintf(path, sizeof(path), "%s/status", dir);
		if ((cap = readnum(dir, "capacity")) < 0 ||
		    readstr(path, status, sizeof(status)) < 0)
			continue;

		/* upright battery that fills in 10 % steps; lightning versions while charging */
		static const char *lvl[] = { "󰂎", "󰁺", "󰁻", "󰁼", "󰁽", "󰁾", "󰁿", "󰂀", "󰂁", "󰂂", "󰁹" };
		static const char *chg[] = { "󰢜", "󰢜", "󰂆", "󰂇", "󰂈", "󰢝", "󰂉", "󰢞", "󰂊", "󰂋", "󰂅" };
		int i = cap < 0 ? 0 : cap > 100 ? 10 : (int)((cap + 5) / 10);

		if (!strcmp(status, "Charging")) {
			snprintf(out, n, "%s %ld%%", chg[i], cap);
		} else if (!strcmp(status, "Discharging")) {
			if ((now = readnum(dir, "energy_now")) >= 0)
				rate = readnum(dir, "power_now");
			else if ((now = readnum(dir, "charge_now")) >= 0)
				rate = readnum(dir, "current_now");
			else
				rate = -1;
			if (rate > 0) {
				mins = now * 60 / rate;
				snprintf(out, n, "%s %ld%% %ld:%02ld", lvl[i], cap, mins / 60, mins % 60);
			} else {
				snprintf(out, n, "%s %ld%%", lvl[i], cap);
			}
		} else {
			/* on the charger but not charging (full, or held at the charge limit) */
			snprintf(out, n, "󰚥 %ld%%", cap);
		}
		break;
	}
	if (d)
		closedir(d);
}

/* CPU (k10temp Tctl) and GPU (amdgpu edge) temperature: "♨ 52°/49°".
 * Found by hwmon name, since the hwmonN numbers can change between boots. */
static void
temps(char *out, size_t n)
{
	DIR *d = opendir("/sys/class/hwmon");
	struct dirent *e;
	char dir[300], path[320], name[32];
	long cpu = -1, gpu = -1;

	*out = '\0';
	while (d && (e = readdir(d))) {
		if (e->d_name[0] == '.')
			continue;
		snprintf(dir, sizeof(dir), "/sys/class/hwmon/%s", e->d_name);
		snprintf(path, sizeof(path), "%s/name", dir);
		if (readstr(path, name, sizeof(name)) < 0)
			continue;
		if (cpu < 0 && !strcmp(name, "k10temp"))
			cpu = readnum(dir, "temp1_input");
		else if (gpu < 0 && !strcmp(name, "amdgpu"))
			gpu = readnum(dir, "temp1_input");
	}
	if (d)
		closedir(d);
	if (cpu >= 0 && gpu >= 0)
		snprintf(out, n, "󰔏 %ld°/%ld°", (cpu + 500) / 1000, (gpu + 500) / 1000);
	else if (cpu >= 0 || gpu >= 0)
		snprintf(out, n, "󰔏 %ld°", ((cpu >= 0 ? cpu : gpu) + 500) / 1000);
}

/* The power plan from powerprofile's state file: "⚙ bal" when picked by hand,
 * "⚙ auto:bal" when it follows the charger. Nothing if there is no file. */
static void
plan(char *out, size_t n)
{
	/* plan, short name, speedometer slow/medium/full or gamepad */
	static const char *names[][3] = {
		{ "battery", "bat", "󰾆" }, { "balanced", "bal", "󰾅" }, { "performance", "perf", "󰓅" }, { "gaming", "game", "󰊗" },
	};
	char buf[64], name[32] = "", how[16] = "";
	const char *s, *icon = "󰓅";
	size_t i;

	*out = '\0';
	if (readstr("/run/powerprofile", buf, sizeof(buf)) < 0 ||
	    sscanf(buf, "%31s %15s", name, how) < 1)
		return;
	s = name;
	for (i = 0; i < sizeof(names) / sizeof(*names); i++)
		if (!strcmp(name, names[i][0])) {
			s = names[i][1];
			icon = names[i][2];
		}
	snprintf(out, n, "%s %s%s", icon, strcmp(how, "pinned") ? "auto:" : "", s);
}

static int
nlsock(int proto, unsigned int groups)
{
	struct sockaddr_nl a = { .nl_family = AF_NETLINK, .nl_groups = groups };
	int s = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, proto);

	if (s >= 0 && bind(s, (struct sockaddr *)&a, sizeof(a)) < 0) {
		close(s);
		s = -1;
	}
	return s;
}

/* While charging, the battery firmware re-reports itself about once a second
 * (new voltage and energy, same status). Attach a socket filter that drops
 * "change@<battery devpath>" uevents in the kernel, so they never wake us;
 * battery percentage and time left are refreshed on the half-minute timer
 * instead. The charger (ACAD, USB-C) is a separate device and still arrives
 * at once. If anything fails, all uevents keep coming as before. */
static void
dropbattery(int fd)
{
	struct sock_filter f[2 + 2 * (256 / 4 + 2) + 2]; /* fits hdr; jumps < 255 */
	struct sock_fprog prog = { .filter = f };
	char dir[300], real[PATH_MAX], hdr[256];
	struct dirent *e;
	DIR *d;
	int len = -1, i, k, found = 0;
	unsigned short n = 0;
	uint32_t v;

	if (fd < 0 || !(d = opendir("/sys/class/power_supply")))
		return;
	while (!found && (e = readdir(d))) {
		snprintf(dir, sizeof(dir), "/sys/class/power_supply/%s", e->d_name);
		found = e->d_name[0] != '.' && sysbattery(dir);
	}
	closedir(d);
	if (found && realpath(dir, real) && !strncmp(real, "/sys/", 5))
		len = snprintf(hdr, sizeof(hdr), "change@%s", real + 4) + 1; /* with NUL */
	if (len <= 0 || len > (int)sizeof(hdr))
		return;

	/* accept anything shorter than the header, else compare it piece by
	 * piece (loads are big-endian); jf jumps to "accept", patched below */
	f[n++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_LEN, 0);
	f[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, len, 0, 0);
	for (i = 0; i < len; i += k) {
		k = len - i >= 4 ? 4 : len - i >= 2 ? 2 : 1;
		v = 0;
		for (int j = 0; j < k; j++)
			v = v << 8 | (unsigned char)hdr[i + j];
		f[n++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_ABS |
		         (k == 4 ? BPF_W : k == 2 ? BPF_H : BPF_B), i);
		f[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, v, 0, 0);
	}
	f[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, 0);          /* drop */
	f[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, 0xffffffff); /* accept */
	for (i = 0; i < n; i++)
		if (BPF_CLASS(f[i].code) == BPF_JMP)
			f[i].jf = n - 1 - i - 1;
	prog.len = n;
	setsockopt(fd, SOL_SOCKET, SO_ATTACH_FILTER, &prog, sizeof(prog));
}

/* Drain a netlink socket; return 1 if anything relevant arrived. */
static int
drain(int fd, int uevent)
{
	static const char *subsys[] = {
		"SUBSYSTEM=power_supply", "SUBSYSTEM=rfkill", "SUBSYSTEM=bluetooth",
	};
	char buf[8192];
	ssize_t r;
	size_t i;
	int hit = 0;

	while ((r = recv(fd, buf, sizeof(buf), 0)) > 0) {
		if (!uevent) {
			hit = 1;
			continue;
		}
		for (i = 0; i < sizeof(subsys) / sizeof(*subsys); i++)
			if (memmem(buf, r, subsys[i], strlen(subsys[i]) + 1))
				hit = 1;
	}
	return hit;
}

int
main(void)
{
	char pp[32], tmp[48], bri[32], vol[32], bt[32], cam[16], net[32], bat[48], clk[64];
	char status[256], last[256] = "";
	struct signalfd_siginfo si;
	struct pollfd fds[4];
	struct timespec ts;
	sigset_t mask;
	Display *dpy;
	time_t t;
	int timeout, update, minute;

	if (!(dpy = XOpenDisplay(NULL))) {
		fputs("dwmstat: cannot open display\n", stderr);
		return 1;
	}
	sigemptyset(&mask);
	sigaddset(&mask, SIGUSR1);
	sigaddset(&mask, SIGTERM);
	sigaddset(&mask, SIGINT);
	sigaddset(&mask, SIGHUP);
	sigprocmask(SIG_BLOCK, &mask, NULL);

	fds[0].fd = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
	fds[1].fd = nlsock(NETLINK_KOBJECT_UEVENT, 1);
	dropbattery(fds[1].fd);
	fds[2].fd = nlsock(NETLINK_ROUTE, RTMGRP_LINK);
	fds[3].fd = ConnectionNumber(dpy); /* readable on X shutdown: exit with X */
	for (int i = 0; i < 4; i++)
		fds[i].events = POLLIN;

	volume(vol, sizeof(vol));
	temps(tmp, sizeof(tmp));
	for (;;) {
		plan(pp, sizeof(pp));
		brightness(bri, sizeof(bri));
		bluetooth(bt, sizeof(bt));
		camera(cam, sizeof(cam));
		wifi(net, sizeof(net));
		battery(bat, sizeof(bat));
		t = time(NULL);
		strftime(clk, sizeof(clk), "%a %d %b %H:%M", localtime(&t));
		{
			/* "a | b | c": empty fields (no backlight, camera off, ...) are skipped */
			const char *parts[] = { pp, tmp, bri, vol, bt, cam, net, bat, clk };
			size_t len = 0;

			status[0] = '\0';
			for (size_t i = 0; i < sizeof(parts) / sizeof(*parts); i++) {
				if (!*parts[i])
					continue;
				len += snprintf(status + len, sizeof(status) - len, "%s%s",
				                len ? " | " : "", parts[i]);
				if (len >= sizeof(status))
					len = sizeof(status) - 1;
			}
			snprintf(status + len, sizeof(status) - len, " ");
		}
		if (strcmp(status, last)) {
			XStoreName(dpy, DefaultRootWindow(dpy), status);
			XFlush(dpy);
			memcpy(last, status, sizeof(last));
		}
		gpucache(dpy);

		do {
			/* sleep until just after the next half-minute boundary.
			 * Temperatures are read only here, not on events (the battery
			 * sends one a second while charging); volume only on the minute */
			clock_gettime(CLOCK_REALTIME, &ts);
			timeout = 30000 - (int)(ts.tv_sec % 30) * 1000 -
			          (int)(ts.tv_nsec / 1000000) + 20;
			minute = ts.tv_sec % 60 >= 30;
			update = 0;
			if (poll(fds, 4, timeout) == 0) {
				temps(tmp, sizeof(tmp));
				if (minute)
					volume(vol, sizeof(vol));
				break;
			}
			if (fds[0].revents & POLLIN) {
				while (read(fds[0].fd, &si, sizeof(si)) == sizeof(si)) {
					if (si.ssi_signo != SIGUSR1)
						return 0;
					update = 1;
				}
				if (update)
					volume(vol, sizeof(vol));
			}
			if (fds[1].fd >= 0 && (fds[1].revents & POLLIN) && drain(fds[1].fd, 1))
				update = 1;
			if (fds[2].fd >= 0 && (fds[2].revents & POLLIN) && drain(fds[2].fd, 0))
				update = 1;
			if (fds[3].revents)
				while (XPending(dpy)) /* IO error handler exits if X is gone */
					XNextEvent(dpy, &(XEvent){ 0 });
		} while (!update);
	}
}
