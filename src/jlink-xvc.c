/*
 * jlink_xvc.c - a single-file SEGGER J-Link -> Xilinx Virtual Cable (XVC)
 *               bridge, so that Xilinx Vivado Hardware Manager can talk to a
 *               J-Link on Linux.
 *
 * WHY THIS EXISTS
 * ---------------
 * Vivado Hardware Manager ships drivers only for Xilinx/FTDI-based cables.
 * A J-Link is not one of them: Vivado's "Open New Target" dialog gives you no
 * J-Link entry, and openFPGALoader's --xvc mode is implemented only for FTDI
 * and CMSIS-DAP cables, so `openFPGALoader -c jlink --xvc` fails with
 * "Jtag: unknown cable type".
 *
 * The escape hatch is XVC: a tiny TCP protocol in which the client (Vivado)
 * sends raw JTAG bit vectors and the server (us) shifts them into the target.
 * This file implements the server side on top of libjaylink, which is the
 * userspace access library for J-Link probes.
 *
 * PROTOCOL SUMMARY (xvcServer_v1.0)
 * ---------------------------------
 *   "getinfo:"                            8 bytes in
 *        -> "xvcServer_v1.0:<max_vector>\n"  NUL-terminated string out
 *   "settck:" + u32 period_ns            11 bytes in
 *        -> u32 period_ns actually used      4 bytes out
 *   "shift:"  + u32 num_bits + TMS + TDI  6 + 4 + ceil(n/8) + ceil(n/8) in
 *        -> TDO                          ceil(n/8) bytes out
 *
 * TMS/TDI/TDO are packed LSB-first within each byte. Every value is a raw
 * little-endian integer; that is fine for a same-machine connection because
 * Vivado runs on x86-64, but it is why this is not portable across
 * endiannesses without byte-swapping.
 *
 * NOTE ON MAX_VECTOR: the XVC specification is ambiguous about whether the
 * number in the getinfo reply is bits or bytes. We advertise 2048 and size
 * our buffers for 2048 *bytes*, which is safe under either reading.
 *
 * LIMITATIONS (deliberate, see README)
 * ------------------------------------
 *   - One client at a time. Vivado opens a single connection.
 *   - Raw JTAG only; no SWD, no ARM core debugging through the DAP.
 *   - No TLS, no authentication. Runtime JTAG access lets the client read or
 *     rewrite the FPGA fabric, so it binds to 127.0.0.1 by default.
 *
 * BUILD
 *   sudo apt install libjaylink-dev build-essential
 *   gcc -O2 -Wall -Wextra src/jlink_xvc.c -o jlink_xvc -ljaylink
 *
 * RUN
 *   sudo ./jlink_xvc            # then point Vivado at 127.0.0.1:2542
 *
 * LICENSE: pick a GPL-compatible licence. libjaylink is distributed under the
 * GNU GPL, and linking against it makes the combined binary a GPL work.
 * Verify the exact version in your distro's libjaylink-dev copyright file
 * (/usr/share/doc/libjaylink-dev/copyright) before you choose.
 */

#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <errno.h>
#include <libjaylink/libjaylink.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/*
 * Older libjaylink releases do not export JAYLINK_DEV_EXT_CAPS_SIZE. Fall
 * back to the documented 256 bytes so the file still builds. If your headers
 * define it, the #ifndef leaves theirs alone.
 */
#ifndef JAYLINK_DEV_EXT_CAPS_SIZE
#define JAYLINK_DEV_EXT_CAPS_SIZE 256
#endif

/* Vector length advertised to Vivado in the getinfo reply. */
#define XVC_MAX_VECTOR   2048u

/*
 * Receive buffers. Sized in bytes for XVC_MAX_VECTOR *bytes* rather than
 * bits, which is deliberately over-provisioned: it makes us safe regardless
 * of how the spec's max-vector number is interpreted.
 */
#define XVC_BUF_BYTES    2048u

#define XVC_DEFAULT_PORT 2542u   /* Vivado's default XVC port */
#define XVC_DEFAULT_KHZ  4000u   /* 4 MHz is plenty for bitstream loading */
#define XVC_MIN_KHZ      100u
#define XVC_MAX_KHZ      12000u  /* JTAG clock ceiling for a J-Link */

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
    /* Deliberately only set a flag. The blocking accept() below is installed
     * without SA_RESTART, so it returns EINTR and the loop exits cleanly. */
}

static const char *jl_strerr(int rc)
{
#ifdef HAVE_JAYLINK_STRERROR
    return jaylink_strerror(rc);
#else
    static char buf[64];
    snprintf(buf, sizeof buf, "libjaylink error %d", rc);
    return buf;
#endif
}

/* Read exactly len bytes. Returns 0 on success, -1 on EOF or hard error. */
static int read_all(int fd, void *buf, size_t len)
{
    uint8_t *p = (uint8_t *)buf;
    while (len > 0) {
        ssize_t n = recv(fd, p, len, 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return -1;   /* peer closed */
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

/* Write exactly len bytes. Returns 0 on success, -1 on error. */
static int write_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

/*
 * Locate, open and configure the first J-Link on the USB bus.
 * On success stores the handle in *out and returns 0.
 */
static int jlink_open(struct jaylink_context **out_ctx,
                      struct jaylink_device_handle **out_devh,
                      unsigned initial_khz, int verbose)
{
    struct jaylink_context *ctx = NULL;
    struct jaylink_device **devs = NULL;
    struct jaylink_device_handle *devh = NULL;
    size_t ndevs = 0;
    uint8_t caps[JAYLINK_DEV_EXT_CAPS_SIZE];
    int rc;

    rc = jaylink_init(&ctx);
    if (rc != JAYLINK_OK) {
        fprintf(stderr, "jlink_xvc: jaylink_init failed: %s\n", jl_strerr(rc));
        return -1;
    }

    rc = jaylink_discovery_scan(ctx, JAYLINK_HIF_USB);
    if (rc != JAYLINK_OK) {
        fprintf(stderr, "jlink_xvc: USB scan failed: %s\n", jl_strerr(rc));
        goto fail;
    }

    rc = jaylink_get_devices(ctx, &devs, &ndevs);
    if (rc != JAYLINK_OK || ndevs == 0) {
        fprintf(stderr, "jlink_xvc: no J-Link found. "
                        "Is it plugged in? Are your udev rules installed?\n");
        goto fail;
    }
    if (verbose)
        fprintf(stderr, "jlink_xvc: %zu J-Link device(s) found, using #0\n",
                ndevs);

    rc = jaylink_open(devs[0], &devh);
    if (rc != JAYLINK_OK) {
        fprintf(stderr, "jlink_xvc: failed to open J-Link: %s\n", jl_strerr(rc));
        goto fail;
    }

    /*
     * Capability handling. A J-Link must be told to use JTAG rather than SWD,
     * but only firmware that advertises SELECT_TIF supports the call.
     */
    memset(caps, 0, sizeof caps);
    if (jaylink_get_caps(devh, caps) != JAYLINK_OK) {
        fprintf(stderr, "jlink_xvc: warning: could not read capabilities\n");
    } else if (jaylink_has_cap(caps, JAYLINK_DEV_CAP_GET_EXT_CAPS)) {
        if (jaylink_get_ext_caps(devh, caps) != JAYLINK_OK)
            fprintf(stderr, "jlink_xvc: warning: no extended capabilities\n");
    }

    if (jaylink_has_cap(caps, JAYLINK_DEV_CAP_SELECT_TIF)) {
        uint8_t prev = 0;
        rc = jaylink_select_interface(devh, JAYLINK_TIF_JTAG, &prev);
        if (rc != JAYLINK_OK) {
            fprintf(stderr, "jlink_xvc: cannot select JTAG: %s\n", jl_strerr(rc));
            goto fail;
        }
    } else if (verbose) {
        fprintf(stderr, "jlink_xvc: probe has no TIF selection, "
                        "assuming it is already in JTAG mode\n");
    }

    /*
     * jaylink_set_speed() takes kHz. Documented behaviour is to return the
     * speed actually achieved, but return conventions vary between versions,
     * so treat a non-positive return as "requested value was accepted" and
     * carry on rather than dividing by zero later.
     */
    rc = jaylink_set_speed(devh, initial_khz);
    if (rc <= 0) {
        if (verbose)
            fprintf(stderr, "jlink_xvc: set_speed(%u kHz): %s "
                            "(continuing)\n", initial_khz, jl_strerr(rc));
    } else if (verbose) {
        fprintf(stderr, "jlink_xvc: JTAG clock %d kHz\n", rc);
    }

    jaylink_free_devices(devs, true);
    *out_ctx = ctx;
    *out_devh = devh;
    return 0;

fail:
    if (devs)
        jaylink_free_devices(devs, true);
    if (devh)
        jaylink_close(devh);
    if (ctx)
        jaylink_exit(ctx);
    return -1;
}

/*
 * Service one Vivado connection until it disconnects.
 * Returns when the client goes away or a fatal protocol error occurs.
 */
static void xvc_serve_client(int cli, struct jaylink_device_handle *devh,
                             int verbose)
{
    static uint8_t tms[XVC_BUF_BYTES];
    static uint8_t tdi[XVC_BUF_BYTES];
    static uint8_t tdo[XVC_BUF_BYTES];
    uint8_t hdr[2];

    while (!g_stop && read_all(cli, hdr, sizeof hdr) == 0) {

        /* ---- getinfo: ------------------------------------------------ */
        if (hdr[0] == 'g' && hdr[1] == 'e') {
            char discard[6];
            char reply[64];
            int n;

            /* "getinfo:" is 8 bytes; 2 already consumed. */
            if (read_all(cli, discard, sizeof discard) < 0)
                return;

            n = snprintf(reply, sizeof reply, "xvcServer_v1.0:%u\n",
                         XVC_MAX_VECTOR);
            /* The reply must be NUL-terminated on the wire. */
            if (write_all(cli, reply, (size_t)n + 1u) < 0)
                return;
            if (verbose)
                fprintf(stderr, "jlink_xvc: getinfo -> %s", reply);
        }

        /* ---- settck: ------------------------------------------------ */
        else if (hdr[0] == 's' && hdr[1] == 'e') {
            char discard[5];
            uint32_t period_ns = 0;
            uint32_t want_khz;
            uint32_t actual_ns;
            int actual;

            /* "settck:" is 7 bytes; 2 already consumed. */
            if (read_all(cli, discard, sizeof discard) < 0)
                return;
            if (read_all(cli, &period_ns, sizeof period_ns) < 0)
                return;

            want_khz = period_ns ? (1000000u / period_ns) : XVC_DEFAULT_KHZ;
            if (want_khz < XVC_MIN_KHZ) want_khz = XVC_MIN_KHZ;
            if (want_khz > XVC_MAX_KHZ) want_khz = XVC_MAX_KHZ;

            actual = jaylink_set_speed(devh, want_khz);
            if (actual <= 0)
                actual = (int)want_khz;

            /* Report what we can actually do, not what was asked for. */
            actual_ns = (uint32_t)(1000000000u / (uint32_t)actual);
            if (write_all(cli, &actual_ns, sizeof actual_ns) < 0)
                return;
            if (verbose)
                fprintf(stderr, "jlink_xvc: settck %u ns -> %d kHz\n",
                        period_ns, actual);
        }

        /* ---- shift: ------------------------------------------------- */
        else if (hdr[0] == 's' && hdr[1] == 'h') {
            char discard[4];
            uint32_t num_bits = 0;
            size_t nbytes;
            uint32_t done = 0;
            int rc;

            /* "shift:" is 6 bytes; 2 already consumed. */
            if (read_all(cli, discard, sizeof discard) < 0)
                return;
            if (read_all(cli, &num_bits, sizeof num_bits) < 0)
                return;

            nbytes = (size_t)((num_bits + 7u) / 8u);
            if (nbytes > XVC_BUF_BYTES) {
                fprintf(stderr, "jlink_xvc: shift of %u bits exceeds buffer\n",
                        num_bits);
                return;
            }
            if (read_all(cli, tms, nbytes) < 0)
                return;
            if (read_all(cli, tdi, nbytes) < 0)
                return;
            memset(tdo, 0, nbytes);

            /*
             * jaylink_jtag_io() takes the vector length as a uint16_t, so a
             * single call tops out at 65535 bits. Chunk anything longer.
             * Chunks are byte-aligned (2048 bits = 256 bytes), which is what
             * makes the "done / 8" byte offset below exact.
             */
            while (done < num_bits) {
                uint32_t chunk = num_bits - done;
                if (chunk > XVC_MAX_VECTOR)
                    chunk = XVC_MAX_VECTOR;

                rc = jaylink_jtag_io(devh,
                                     tms + (done / 8u),
                                     tdi + (done / 8u),
                                     tdo + (done / 8u),
                                     (uint16_t)chunk,
                                     JAYLINK_JTAG_VERSION_3);
                if (rc != JAYLINK_OK) {
                    fprintf(stderr, "jlink_xvc: JTAG IO failed at bit %u: %s\n",
                            done, jl_strerr(rc));
                    return;
                }
                done += chunk;
            }

            if (write_all(cli, tdo, nbytes) < 0)
                return;
        }

        /* Unknown command: the protocol has gone off the rails. */
        else {
            fprintf(stderr, "jlink_xvc: unknown command 0x%02x 0x%02x\n",
                    hdr[0], hdr[1]);
            return;
        }
    }
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage: %s [-v] [-p port] [-s khz]\n"
        "  -v        verbose logging to stderr\n"
        "  -p port   TCP port to listen on (default %u)\n"
        "  -s khz    initial JTAG clock in kHz (default %u)\n"
        "\n"
        "Then in Vivado: Open Hardware Manager > Open target >\n"
        "Open New Target > Local server > Add Xilinx Virtual Cable (XVC) >\n"
        "host 127.0.0.1, port as printed below.\n",
        prog, XVC_DEFAULT_PORT, XVC_DEFAULT_KHZ);
}

int main(int argc, char **argv)
{
    unsigned port = XVC_DEFAULT_PORT;
    unsigned khz  = XVC_DEFAULT_KHZ;
    int verbose   = 0;
    int opt;

    struct jaylink_context *ctx = NULL;
    struct jaylink_device_handle *devh = NULL;
    struct sockaddr_in addr;
    struct sigaction sa;
    int srv, one = 1, cli;

    while ((opt = getopt(argc, argv, "vp:s:h")) != -1) {
        switch (opt) {
        case 'v': verbose = 1; break;
        case 'p':
            port = (unsigned)strtoul(optarg, NULL, 0);
            if (port == 0 || port > 65535u) {
                fprintf(stderr, "jlink_xvc: bad port %s\n", optarg);
                return 2;
            }
            break;
        case 's':
            khz = (unsigned)strtoul(optarg, NULL, 0);
            if (khz < XVC_MIN_KHZ || khz > XVC_MAX_KHZ) {
                fprintf(stderr, "jlink_xvc: speed must be %u-%u kHz\n",
                        XVC_MIN_KHZ, XVC_MAX_KHZ);
                return 2;
            }
            break;
        default:
            usage(argv[0]);
            return 2;
        }
    }

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;              /* no SA_RESTART: we want accept() to abort */
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);     /* a vanished client must not kill us */

    if (jlink_open(&ctx, &devh, khz, verbose) != 0)
        return 1;

    srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        perror("jlink_xvc: socket");
        goto cleanup;
    }
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);

    memset(&addr, 0, sizeof addr);
    addr.sin_family      = AF_INET;
    addr.sin_port        = htons((uint16_t)port);
    /*
     * Loopback only. Anyone who can reach this port can reconfigure the FPGA,
     * so exposure to a network is an explicit opt-in you would have to edit in.
     */
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(srv, (struct sockaddr *)&addr, sizeof addr) < 0 ||
        listen(srv, 1) < 0) {
        perror("jlink_xvc: bind/listen");
        close(srv);
        goto cleanup;
    }

    fprintf(stderr, "jlink_xvc: ready on 127.0.0.1:%u (Ctrl-C to stop)\n", port);

    while (!g_stop) {
        cli = accept(srv, NULL, NULL);
        if (cli < 0) {
            if (errno == EINTR)
                continue;
            perror("jlink_xvc: accept");
            break;
        }

        setsockopt(cli, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        fprintf(stderr, "jlink_xvc: Vivado connected\n");

        xvc_serve_client(cli, devh, verbose);

        close(cli);
        fprintf(stderr, "jlink_xvc: Vivado disconnected\n");

        if (verbose)
            fprintf(stderr, "jlink_xvc: waiting for next connection\n");
    }

    close(srv);
    fprintf(stderr, "jlink_xvc: shutting down\n");

cleanup:
    if (devh)
        jaylink_close(devh);
    if (ctx)
        jaylink_exit(ctx);
    return 0;
}