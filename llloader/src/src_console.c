// Copyright 2026 by Frobenius Norm LLC 2026-07-07 00:00:00
//
// OTA llloader -- console rung (UART transport). See src_console.h.

#include "src_console.h"
#include "llloader_query.h"
#include "llloader_led.h"     //!< the status LED; a no-op unless LOADER_LED_GPIO is set

#include <stdio.h>
#include <string.h>
#include "esp_rom_sys.h"   //!< esp_rom_printf: the only print that survives this rung owning UART0

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "driver/uart.h"

static const char *TAG = "console";

#define CON_UART        UART_NUM_0
/*! 8192, AND ENLARGING IT DOES NOT HELP -- MEASURED, SO DO NOT TRY IT AGAIN.
    The obvious reading of `stalled with N bytes left` is that this ring overflows while
    `ota_writer` is busy in flash and the unabsorbed inflow is dropped.  At 115200 baud, 8192 B is
    ~0.7 s of inflow and the observed shortfall was ~4.6 s worth, so the arithmetic looked
    compelling.  IT IS WRONG.  Measured 2026-09-26 on the 4WD, same 1,927,632-byte image, same
    sender flags, ring raised 8x to 65536:

        CON_RXBUF  8192  -> stalled with 53113 bytes left
        CON_RXBUF 65536  -> stalled with 52998 bytes left      (0.2% different)

    An 8x larger ring recovered 115 bytes, so ring CAPACITY is not the limiting factor and the loss
    is not an overflow of this buffer.
    LEADING HYPOTHESIS, UNTESTED, recorded so the next attempt starts past the one that failed: the
    bytes are lost BEFORE the ring, in the UART's 128-byte hardware FIFO.  An ESP32 flash erase/write
    can stall an ISR that is not in IRAM, and if the UART interrupt does not run the FIFO overruns
    regardless of how large the ring behind it is -- which is exactly the shape of a result that does
    not respond to ring size.  If that is right the fixes are an IRAM-safe UART ISR, real flow
    control, or not streaming during a flash write at all (an ACK per chunk), and NOT a bigger
    buffer.  See [B644]. */
#define CON_RXBUF       8192
#define CON_MAGIC       "LLIB"
#define CON_HDR_LEN     40            // 4 magic + 4 size + 32 sha256
#define CON_WAIT_HDR_MS 300000        // 5 min for an operator to start the push
#define CON_WAIT_BODY_MS 20000        // per-chunk stall timeout once the stream is flowing


/*! [P236] THE FRAME.  Magic `LLIB`, a 40-byte header (magic, size LE32, sha256), then the body as
    LLIP `db` chunks: a line `(db SEQ LEN CRC)` and
    exactly LEN raw bytes, CRC being the byte-wise Fletcher-16 of tools/llip `fletcher16_bytes`.
    Replies are lines on this UART: `ACK N` (everything through N is written; `ACK -1` opens,
    after the slot erase) and `NAK N` (resend from N).  Once a NAK is sent the receiver stays
    silent on further bad chunks until a good one lands, so a window of chunks in flight costs
    one NAK, not one per chunk.  LEN is at most the writer's buffer (OTA_CHUNK_BYTES, 4096, half
    CON_RXBUF), and the sender keeps at most two chunks in flight. */
#define CON_DB_NAKS     64            //!< retransmissions allowed for the whole image
//! [P236] After `ACK -1` both ends switch to this rate for the body; 0 stays at the console rate.
//! The banner names it, and con_close restores the console rate.
#ifndef LLLOADER_CON_FAST_BAUD
#define LLLOADER_CON_FAST_BAUD 921600
#endif
#ifdef CONFIG_ESP_CONSOLE_UART_BAUDRATE
#define CON_BASE_BAUD   CONFIG_ESP_CONSOLE_UART_BAUDRATE
#else
#define CON_BASE_BAUD   115200
#endif

typedef struct {
    size_t remaining;
    bool   installed;
    bool   fast_pending;          // [P236] switch to LLLOADER_CON_FAST_BAUD after `ACK -1`
    bool   ack_owed;              // [P236] ACK the last chunk at the next read, after its flash write
    bool   nak_latched;           // [P236] a NAK is outstanding; stay silent until a good chunk
    int32_t seq;                  // [P236] next expected SEQ
    int    naks;
} con_ctx_t;

// Single-shot loader: one console source at a time.
static image_source_t s_src;
static con_ctx_t      s_ctx;

// Read exactly `len` bytes into buf, bounded by an absolute deadline. Returns bytes read
// (== len on success, < len if the deadline passed with the frame incomplete).
//! --- [P253] step C: answering `(ota-state)` / `(ota-ladder)` while waiting for an image ---
//! See src_console.h for why this lives inside the magic scan rather than beside it.
static llloader_status_fn s_status_fn = NULL;

void llloader_console_set_status_provider(llloader_status_fn fn)
{
    s_status_fn = fn;
}

static int read_exact(uint8_t *buf, int len, int64_t deadline_us)
{
    int n = 0;
    while (n < len) {
        int64_t left_us = deadline_us - esp_timer_get_time();
        if (left_us <= 0) break;
        TickType_t ticks = pdMS_TO_TICKS((uint32_t) (left_us / 1000));
        if (ticks == 0) ticks = 1;
        int r = uart_read_bytes(CON_UART, buf + n, len - n, ticks);
        if (r < 0) break;
        n += r;
    }
    return n;
}

static void con_db_reply(const char *verb, int32_t n)
{
    char l[24];
    int k = snprintf(l, sizeof l, "%s %ld\n", verb, (long) n);
    uart_write_bytes(CON_UART, l, k);
}

static uint32_t con_fletcher16(const uint8_t *p, size_t n)
{
    uint32_t a = 0, b = 0;
    while (n--) { a = (a + *p++) % 255; b = (b + a) % 255; }
    return b * 256 + a;
}

//! One delivered chunk per call.  A header line is found by its `(db ` wherever it sits in the
//! line, so a lost frame resynchronises on the next header rather than wedging.
static int con_read_db(con_ctx_t *c, uint8_t *buf, size_t max)
{
    if (c->ack_owed) { con_db_reply("ACK", c->seq - 1); c->ack_owed = false; }
    if (c->fast_pending) {
        uart_wait_tx_done(CON_UART, pdMS_TO_TICKS(200));       //!< `ACK -1` leaves at the old rate
        uart_set_baudrate(CON_UART, LLLOADER_CON_FAST_BAUD);
        c->fast_pending = false;
    }
    if (c->remaining == 0) return 0;
    for (;;) {
        char line[48];
        int n = 0;
        uint8_t ch;
        for (;;) {
            if (uart_read_bytes(CON_UART, &ch, 1, pdMS_TO_TICKS(CON_WAIT_BODY_MS)) != 1) {
                esp_rom_printf("console: stalled at chunk %ld with %u bytes left\n",
                               (long) c->seq, (unsigned) c->remaining);
                return -1;
            }
            if (ch == '\n') break;
            if (n == (int) sizeof line - 1) { memmove(line, line + 1, n - 1); n--; }
            line[n++] = (char) ch;
        }
        line[n] = '\0';
        const char *h = strstr(line, "(db ");
        long seq = -1, len = -1;
        unsigned long crc = 0;
        bool ok = h && sscanf(h, "(db %ld %ld %lu)", &seq, &len, &crc) == 3
                    && len > 0 && (size_t) len <= max && (size_t) len <= c->remaining;
        if (ok) {
            int64_t dl = esp_timer_get_time() + (int64_t) CON_WAIT_BODY_MS * 1000;
            ok = read_exact(buf, (int) len, dl) == len && con_fletcher16(buf, (size_t) len) == crc;
        }
        if (ok && seq == c->seq) {
            c->seq++;
            c->remaining -= (size_t) len;
            c->ack_owed = true;
            c->nak_latched = false;
            return (int) len;
        }
        if (ok && seq < c->seq) { con_db_reply("ACK", c->seq - 1); continue; }   //!< its ACK was lost
        if (!c->nak_latched) {
            if (++c->naks > CON_DB_NAKS) {
                esp_rom_printf("console: %d retransmissions -- giving up\n", c->naks - 1);
                return -1;
            }
            con_db_reply("NAK", c->seq);
            c->nak_latched = true;
        }
    }
}

static int con_read(image_source_t *self, uint8_t *buf, size_t max)
{
    return con_read_db((con_ctx_t *) self->ctx, buf, max);
}

static void con_close(image_source_t *self)
{
    con_ctx_t *c = (con_ctx_t *) self->ctx;
    if (c != NULL && c->installed) {
        uart_wait_tx_done(CON_UART, pdMS_TO_TICKS(200));
        uart_set_baudrate(CON_UART, CON_BASE_BAUD);             //!< the verdict and the VM read at this rate
        uart_driver_delete(CON_UART);
        c->installed = false;
    }
    self->ctx = NULL;
}

image_source_t *llloader_console_open(bool want_golden)
{
    (void) want_golden;  // operator chooses the image

    if (!uart_is_driver_installed(CON_UART)) {
        if (uart_driver_install(CON_UART, CON_RXBUF, 0, 0, NULL, 0) != ESP_OK) {
            ESP_LOGW(TAG, "uart driver install failed -> rung unavailable");
            return NULL;
        }
    }
    // RX (operator->device) is independent of the ESP_LOG TX stream, so log noise never corrupts
    // the inbound frame. Flush any stale bytes before announcing readiness.
    uart_flush_input(CON_UART);
    /*! CYAN, PULSED -- the one state that is WAITING FOR A PERSON.  Solid colours say what the
        situation IS; the pulse says it needs you.  See llloader_led.h. */
    llloader_led_set(LLLOADER_LED_CONSOLE_WAIT);
    //! The sender picks chunks when this line offers LLIB; keep both magics named here.
    esp_rom_printf("console: CONSOLE READY -- push LLIB frame within %ds (llloader_send.py; body at %d baud)\n",
                   CON_WAIT_HDR_MS / 1000, LLLOADER_CON_FAST_BAUD ? LLLOADER_CON_FAST_BAUD : CON_BASE_BAUD);

    /* RESYNCHRONISE ON THE MAGIC -- DO NOT DEMAND IT AT OFFSET 0.
       This used to read CON_HDR_LEN bytes and reject unless byte 0 began "LLIM", which makes the
       rung fail whenever ANYTHING precedes the header in the RX buffer: a stale byte from an
       earlier attempt, a fragment of a previous push, line noise on the console UART.  One extra
       leading byte was enough to lose the whole recovery, and the report it produced --
       "no valid frame (got 40 bytes)" with CON_HDR_LEN also 40 -- reads like a short read or a
       timeout, which is where the diagnosis went instead.  Observed 2026-09-26: a full 40 bytes
       read well inside the 300 s window and refused on the memcmp.
       This is the LAST rung: INSTALL is exhausted and RECOVER found no golden image, so the board
       is off the network and the console is the only channel left.  It must not be lost to a
       leading byte.  Scanning costs a byte-at-a-time read until the magic lands and nothing after.
       The deadline still bounds the whole search, so a console that never carries a frame still
       gives up exactly as before. */
    int64_t deadline = esp_timer_get_time() + (int64_t) CON_WAIT_HDR_MS * 1000;
    uint8_t hdr[CON_HDR_LEN];

    /* [P253] step C + [B741]: ONE PURE SCANNER OWNS THE RX DECISION.
       It watches for the `LLIB` magic AND answers `(ota-...)` queries that arrive while we wait, and
       it lives in llloader_query.c so both behaviours are host-testable -- 43 arms, including the
       interleaved case that used to require flashing a board and pushing a query and an image at
       once.  What is left here is only the IDF: read a byte, write a reply.

       THE HAND-ROLLED MATCHER THIS REPLACED HAD A REAL BUG ([B741]): its backtrack reset `matched`
       to 1 where `LLIM` needs 2, so a magic embedded after a partial match -- `LLLIM`, the case its
       own comment claimed to handle -- was MISSED, and the symptom was indistinguishable from a
       disconnected cable (300 s of silence, then "rung unavailable"). */
    llloader_rx_t rx;
    llloader_rx_init(&rx);
    for (;;) {
        uint8_t b;
        if (read_exact(&b, 1, deadline) != 1) {
            esp_rom_printf("console: no frame magic within the window (skipped %d, %d to queries)"
                          " -> rung unavailable\n", rx.skipped, rx.qbytes);
            uart_driver_delete(CON_UART);
            return NULL;
        }
        /* THE PROVIDER IS PASSED, NOT CALLED.  It used to be invoked here, per byte, which meant
           an NVS open plus two reads plus two partition lookups for EVERY received byte -- and
           during an image push those interleave with the flash writes the push is making ([B644]).
           The scanner calls it once, when a frame completes and only if that frame needs it. */
        /*! TICKED FROM THE BYTE LOOP, which is why no render task exists.  It rate-limits
            itself to 400 ms, so calling it per received byte costs one esp_timer read. */
        llloader_led_tick();
        llloader_rx_ev_t ev = llloader_rx_feed(&rx, (char) b, CON_MAGIC, s_status_fn);
        if (ev == LLLOADER_RX_MAGIC) {
            memcpy(hdr, CON_MAGIC, 4);       /* the scanner consumed them; the header needs them */
            if (rx.skipped != 0 || rx.qbytes != 0) {
                /* [B755] esp_rom_printf, NOT ESP_LOGW -- THIS LINE WAS THE CRASH.  Decoded
                   backtrace, control build, 2026-10-05:
                     llloader_console_open src_console.c:217 -> esp_log_va -> esp_log_is_tag_loggable
                     -> esp_log_level_get_timeout -> log_level_get -> esp_log_impl_lock_timeout
                     -> xQueueSemaphoreTake -> assert failed (pxQueue->uxItemSize == 0)
                   The loader rebooted mid-push, the pusher (already past its --wait-ready match on
                   the FIRST boot's banner) streamed 1.86 MB into the SECOND boot's magic scanner,
                   and reported `sent 1859088/1859088` with nothing installed.
                   THE FIX WAS ALREADY WRITTEN FOURTEEN LINES BELOW, for the reply path, with a
                   comment naming this exact UART-ownership hazard and the button-task crash it
                   shares a cause with -- and this call two lines above it was left as ESP_LOGW.
                   Patch the class, not the site. */
                esp_rom_printf("console: resynchronised on frame magic after %d stray byte(s), %d to queries\n",
                               rx.skipped, rx.qbytes);
            }
            break;
        }
        if (ev == LLLOADER_RX_REPLY) {
            for (int i = 0; i < rx.nreplies; i++) {
                /* STRAIGHT OUT THE UART, not via llloader_llip_emit()/stdout.  stdout is shared
                   with ESP_LOG, and a reply is an ANSWER rather than a narration: through the log
                   stream a log line could interleave into the middle of a frame the asker is
                   parsing.  The owner's ruling is UART only, and this is what that means in code. */
                uart_write_bytes(CON_UART, rx.replies[i], strlen(rx.replies[i]));
                uart_write_bytes(CON_UART, "\n", 1);
            }
            /* esp_rom_printf, NOT ESP_LOGI, AND THIS IS A BUG FIX.  This rung owns UART0 via
               uart_driver_install() for its whole window, and ESP_LOG from inside it DOES NOT REACH
               THE TRANSCRIPT -- measured 2026-10-03: four `(ota-rung ...)` replies were observed
               crossing the wire while the matching "answered a query with 4 frame(s)" line appeared
               in no capture at all.  So the one diagnostic that would explain a query's fate was
               invisible exactly where it was needed, and a query that produced nothing could not be
               told from one that was never seen.  Same UART-ownership problem that crashed the
               button task ([B741]'s neighbour), arriving as a BLIND INSTRUMENT rather than a crash,
               which is the harder half to notice. */
            esp_rom_printf("console: answered a query with %d frame(s)\n", rx.nreplies);
        }
        else if (ev == LLLOADER_RX_BAD_QUERY) {
            /* Report BOTH shapes.  why != OK means it did not parse; why == OK means it parsed and
               produced nothing (a command, an inbound reply, or a reply that could not be built) --
               and those are different findings that used to look identical from outside. */
            if (rx.why != LLLOADER_LLIP_OK) {
                esp_rom_printf("console: query NOT PARSED (%s) -- discarded\n",
                               llloader_llip_errstr(rx.why));
            }
            else if (rx.nreplies < 0) {
                //! A DEFECT, not a policy: the frame was ours and the reply could not be built --
                //! a missing status provider, or a field the writer refused.
                esp_rom_printf("console: query parsed but the reply COULD NOT BE BUILT"
                               " (missing status provider, or a refused field)\n");
            }
            else {
                //! Not a defect: a command needing auth, or an inbound reply.  Nothing to send.
                esp_rom_printf("console: query parsed, nothing to answer"
                               " (a command pre-auth, or an inbound reply)\n");
            }
        }
    }

    int got = read_exact(hdr + 4, CON_HDR_LEN - 4, deadline);
    if (got != CON_HDR_LEN - 4) {
        esp_rom_printf("console: frame header incomplete (got %d of %d after magic) -> rung unavailable\n",
                 got, CON_HDR_LEN - 4);
        uart_driver_delete(CON_UART);
        return NULL;
    }

    uint32_t size = (uint32_t) hdr[4]
                  | ((uint32_t) hdr[5] << 8)
                  | ((uint32_t) hdr[6] << 16)
                  | ((uint32_t) hdr[7] << 24);
    if (size == 0) {
        esp_rom_printf("console: frame declares 0 bytes -> ignoring\n");
        uart_driver_delete(CON_UART);
        return NULL;
    }

    memset(&s_src, 0, sizeof(s_src));
    static const uint8_t zero32[32] = {0};
    if (memcmp(hdr + 8, zero32, 32) != 0) {
        memcpy(s_src.expected_sha256, hdr + 8, 32);
        s_src.have_sha256 = true;
    }

    s_ctx.remaining   = size;
    s_ctx.installed   = true;
    s_ctx.seq         = 0;        //!< [P236] the first read sends `ACK -1`: the slot erase is done
    s_ctx.ack_owed    = true;
    s_ctx.fast_pending = LLLOADER_CON_FAST_BAUD != 0;
    s_ctx.nak_latched = false;
    s_ctx.naks        = 0;

    s_src.name       = "console-uart";
    s_src.total_size = size;
    s_src.ctx        = &s_ctx;
    s_src.read       = con_read;
    s_src.close      = con_close;

    esp_rom_printf("console: frame accepted: %u bytes%s%s\n", (unsigned) size,
             s_src.have_sha256 ? " +sha256" : " UNVERIFIED", "");
    return &s_src;
}
