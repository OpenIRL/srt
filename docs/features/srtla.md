# SRTLA Receiver

This feature exists only in the OpenIRL fork of SRT. It is not part of Haivision SRT.

SRTLA (SRT Link Aggregation) carries one SRT stream over several network links at once,
for example several cellular modems. This fork adds the receiver side to libsrt: a listener
accepts the bonded links on its own UDP port and delivers them as one SRT connection.

The receiver is implemented in `srtcore/srtla_rec.h` and `srtcore/srtla_rec.cpp`.
These two files are licensed AGPL-3.0-only. See [LICENSING.md](../../LICENSING.md).

- [Build](#build)
- [Compatible senders](#compatible-senders)
- [Socket option](#socket-option)
- [Statistics](#statistics)
- [Example](#example)
- [Limits](#limits)
- [Known issues](#known-issues)

## Build

There is no build option. Every build of this tree includes the SRTLA receiver.
The usual build options apply ([build-options.md](../build/build-options.md)).

## Compatible senders

- `srtla_send` from the BELABOX `srtla` project, with an SRT caller connected to it.

## Socket option

| Name         | Value | Type   | Default | Set                  |
| ------------ | ----- | ------ | ------- | -------------------- |
| `SRTO_SRTLA` | 120   | `bool` | false   | before `srt_bind()`  |

Declared in `srtcore/srt.h`. Both `bool` and `int` values are accepted.

- Set it on the listener before `srt_bind()`. The listener port then accepts SRTLA senders.
- Accepted sockets inherit the option. It can be read back with `srt_getsockflag()`.
- The receiver latency of accepted connections is at least 1000 ms. A lower `SRTO_RCVLATENCY`
  or `SRTO_LATENCY` is raised on accept, and the raised value is negotiated with the sender.
- The option was named `SRTO_SRTLAPATCHES` in `v1.5.4+openirl.1`.

See also [SRTO_SRTLA](../API/API-socket-options.md#SRTO_SRTLA) in the socket option reference.

## Statistics

Declared in `srtcore/srt.h`:

```c
#define SRT_SRTLA_MAX_PEERS 16

typedef struct SRT_SRTLA_PEER_STATS_ {
    uint32_t connectionId;      // Anonymous keyed hash of IP:port, stable per listener
    uint32_t kbpsRecvRate;      // total receive rate, kbps (incl. retransmissions & control)
    uint32_t kbpsRecvUnique;    // first-seen (non-duplicate) receive rate, kbps
    int32_t  transitUs;         // smoothed relative one-way transit (consumer anchors RTT to msRTT)
    uint32_t usJitter;          // smoothed jitter, microseconds (RFC 3550)
    uint64_t establishedMs;     // link start, demux monotonic milliseconds
} SRT_SRTLA_PEER_STATS;

typedef struct SRT_SRTLA_STATS_ {
    int      valid;             // 1 if a bound SRTLA group was found for the socket, else 0
    uint8_t  version;           // 2
    uint8_t  numPeers;
    uint64_t nowMs;             // demux monotonic "now" (derive uptime = nowMs - establishedMs)
    SRT_SRTLA_PEER_STATS peers[SRT_SRTLA_MAX_PEERS];
} SRT_SRTLA_STATS;

SRT_API int srt_srtla_stats(SRTSOCKET u, SRT_SRTLA_STATS* stats);
```

- Call it on an accepted socket. It returns 0 on success and `SRT_ERROR` for an invalid socket
  or a `NULL` pointer.
- On a socket that was not accepted through an SRTLA sender, it returns 0 with `valid == 0`.
- One entry in `peers` per link, `numPeers` entries in total, at most `SRT_SRTLA_MAX_PEERS`.
- Link uptime in milliseconds is `nowMs - establishedMs`.
- `transitUs` is in microseconds and relative, not an absolute delay. Compare it between links,
  or anchor it to `msRTT` from `srt_bstats()`.

**Fields added to `SRT_TRACEBSTATS`.** These are available on every connection:

| Field                      | Type     | Meaning                                                                  |
| -------------------------- | -------- | ------------------------------------------------------------------------ |
| `pktRcvLossConfirmed`      | `int`    | Packets the receiver concluded were lost and requested again (interval)  |
| `pktRcvLossConfirmedTotal` | `int`    | Same, total                                                              |
| `pctSndQuality`            | `double` | `100 * pktSentUnique / (pktSentUnique + pktRetrans + pktSndDrop)`         |
| `pctRcvQuality`            | `double` | `100 * pktRecvUnique / (pktRecvUnique + pktRcvLossConfirmed)`             |

The two percentages cover the last completed one-second window. They do not depend on the `clear`
argument of `srt_bstats()`. Both are 100 for an idle window.

## Example

A listener that accepts one bonded stream and prints the link statistics once per second.

```c
#include <srt/srt.h>
#include <arpa/inet.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

int main(void)
{
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family      = AF_INET;
    sa.sin_port        = htons(5000);
    sa.sin_addr.s_addr = htonl(INADDR_ANY);

    srt_startup();
    SRTSOCKET ls = srt_create_socket();

    int yes = 1;
    if (srt_setsockflag(ls, SRTO_SRTLA, &yes, sizeof yes) != 0  /* before srt_bind */
        || srt_bind(ls, (struct sockaddr*)&sa, sizeof sa) != 0
        || srt_listen(ls, 1) != 0)
    {
        fprintf(stderr, "listener: %s\n", srt_getlasterror_str());
        return 1;
    }

    SRTSOCKET s = srt_accept(ls, NULL, NULL);
    if (s == SRT_INVALID_SOCK)
    {
        fprintf(stderr, "accept: %s\n", srt_getlasterror_str());
        return 1;
    }

    char   buf[1500];
    time_t last = time(NULL);
    while (srt_recvmsg(s, buf, sizeof buf) > 0)
    {
        if (time(NULL) == last)
            continue;
        last = time(NULL);

        SRT_SRTLA_STATS st;
        if (srt_srtla_stats(s, &st) != 0 || !st.valid)
            continue;
        for (int i = 0; i < st.numPeers; ++i)
        {
            const SRT_SRTLA_PEER_STATS* p = &st.peers[i];
            printf("link %08x: %u kbps (%u kbps unique), jitter %u us, up %llu ms\n",
                   p->connectionId, p->kbpsRecvRate, p->kbpsRecvUnique, p->usJitter,
                   (unsigned long long)(st.nowMs - p->establishedMs));
        }
    }

    srt_close(s);
    srt_close(ls);
    srt_cleanup();
    return 0;
}
```

On the sender, point `srtla_send` at port 5000 and connect the SRT caller to `srtla_send`.

## Limits

- At most 16 links per sender (`SRT_SRTLA_MAX_PEERS`).
- Minimum receiver latency of 1000 ms on SRTLA connections.
- A link that sends nothing for 10 s is removed. After 4 s of silence the receiver sends it
  keepalives once per second, so a link that comes back within that time keeps its place.
- A listener with `SRTO_SRTLA` accepts only SRTLA senders. A plain SRT caller cannot connect
  to it directly. Use a separate listener without the option for plain SRT.

## Known issues

None at the moment. Report problems in the SRTLA parts on
[OpenIRL/srt](https://github.com/OpenIRL/srt/issues).
