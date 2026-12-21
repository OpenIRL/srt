/*
 * srtla_rec — SRTLA receiver demux for libsrt
 * Copyright (c) 2026 sr digital / servusrene
 *
 * SPDX-License-Identifier: AGPL-3.0-only
 *
 * AGPL-3.0-only. See srtla_rec.h for the full license header and LICENSING.md
 * (repo root) for how it scopes against the MPL-2.0 base.
 * Original, independent implementation of the SRTLA receiver protocol.
 */

#include "platform_sys.h"

#include <algorithm>
#include <vector>

#include "srt_attr_defs.h" // HAVE_CXX11
#if HAVE_CXX11
#include <random>
#elif defined(_WIN32)
#error "SRTLA needs C++11 on Windows (no C++03 CSPRNG)"
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include "srtla_rec.h"
#include "channel.h"
#include "packet.h"
#include "queue.h"   // CUnit
#include "core.h"    // CUDT
#include "api.h"     // CUDTUnited, SocketKeeper
#include "logging.h"

using namespace srt;
using namespace srt::sync;
using namespace srt_logging;

namespace
{
// Inverse time constant (~1 s) for the per-link EWMAs / rate decay (time-weighted).
const double EWMA_INV_TAU = 1.0 / 1000000.0;

inline void store_be16(uint8_t* p, uint16_t v)
{
    p[0] = uint8_t(v >> 8);
    p[1] = uint8_t(v);
}
inline void store_be32(uint8_t* p, uint32_t v)
{
    p[0] = uint8_t(v >> 24);
    p[1] = uint8_t(v >> 16);
    p[2] = uint8_t(v >> 8);
    p[3] = uint8_t(v);
}
} // namespace

// --------------------------------------------------------------------------
// Construction
// --------------------------------------------------------------------------

srt::SrtlaRec::SrtlaRec(CChannel* chan)
    : m_pChannel(chan)
    , m_IdKey()
    , m_HaveTimers(false)
{
    if (!fillRandom(m_IdKey, sizeof m_IdKey))
        LOGC(cnlog.Error, log << "SRTLA: no random source, link connection ids are not keyed");
}

srt::SrtlaRec::~SrtlaRec() {}

// --------------------------------------------------------------------------
// Utilities
// --------------------------------------------------------------------------

uint16_t srt::SrtlaRec::peekType(const CPacket& pkt)
{
    // The 16-byte header has been converted to host byte order by the channel.
    // The wire "type" field is the top 16 bits of the first header word, which is
    // endianness-independent once the word is a host-order integer.
    return uint16_t((const_cast<CPacket&>(pkt).getHeader()[SRT_PH_SEQNO] >> 16) & 0xFFFF);
}

// Reconstruct the network-order (wire) datagram from a CPacket the channel already
// converted to host order (reverses toHostByteOrder's word swaps). Needed for opaque
// byte arrays (group ids, verbatim keepalives). Returns the datagram length in @a out.
size_t srt::SrtlaRec::rebuildWire(const CPacket& pkt, uint8_t* out, size_t outcap)
{
    CPacket&     p    = const_cast<CPacket&>(pkt);
    const size_t plen = p.getLength();
    // Test plen before adding 16 so a sub-header length underflow cannot wrap the sum.
    if (plen > outcap)
        return 0;
    const size_t total = 16 + plen;
    if (total > outcap)
        return 0;

    const uint32_t* hdr = p.getHeader();
    for (int i = 0; i < 4; ++i)
        store_be32(out + std::ptrdiff_t(4) * i, hdr[i]);

    const uint8_t* pl = (const uint8_t*)p.data();
    if (p.isControl())
    {
        const size_t nwords = plen / 4;
        const uint32_t* plw = (const uint32_t*)p.data();
        for (size_t w = 0; w < nwords; ++w)
            store_be32(out + 16 + 4 * w, plw[w]);
        // trailing bytes (plen % 4) were never word-swapped; copy verbatim
        for (size_t b = nwords * 4; b < plen; ++b)
            out[16 + b] = pl[b];
    }
    else
    {
        memcpy(out + 16, pl, plen);
    }
    return total;
}

// Connection id of a link: SipHash-2-4 of its address bytes and port (network order),
// keyed with m_IdKey and truncated to 32 bits. The stats publish it; without the key an
// address cannot be confirmed against it, and a known (address, id) pair does not reveal
// the key. Stable for an address while this demux exists.
uint32_t srt::SrtlaRec::linkId(const sockaddr_any& addr) const
{
    uint8_t buf[18];
    size_t  n = 0;
    if (addr.family() == AF_INET)
    {
        memcpy(buf, &addr.sin.sin_addr, 4);
        memcpy(buf + 4, &addr.sin.sin_port, 2);
        n = 6;
    }
    else
    {
        memcpy(buf, &addr.sin6.sin6_addr, 16);
        memcpy(buf + 16, &addr.sin6.sin6_port, 2);
        n = 18;
    }
    return uint32_t(siphash24(m_IdKey, buf, n));
}

namespace
{
inline uint64_t rotl64(uint64_t x, int b) { return (x << b) | (x >> (64 - b)); }

inline uint64_t load64le(const uint8_t* p)
{
    uint64_t v = 0;
    for (int i = 7; i >= 0; --i)
        v = (v << 8) | p[i];
    return v;
}

inline void sipround(uint64_t& v0, uint64_t& v1, uint64_t& v2, uint64_t& v3)
{
    v0 += v1; v1 = rotl64(v1, 13); v1 ^= v0; v0 = rotl64(v0, 32);
    v2 += v3; v3 = rotl64(v3, 16); v3 ^= v2;
    v0 += v3; v3 = rotl64(v3, 21); v3 ^= v0;
    v2 += v1; v1 = rotl64(v1, 17); v1 ^= v2; v2 = rotl64(v2, 32);
}
} // namespace

// SipHash-2-4 (Aumasson, Bernstein), reference algorithm.
uint64_t srt::SrtlaRec::siphash24(const uint8_t key[16], const uint8_t* in, size_t n)
{
    const uint64_t k0 = load64le(key);
    const uint64_t k1 = load64le(key + 8);
    uint64_t v0 = k0 ^ 0x736f6d6570736575ULL;
    uint64_t v1 = k1 ^ 0x646f72616e646f6dULL;
    uint64_t v2 = k0 ^ 0x6c7967656e657261ULL;
    uint64_t v3 = k1 ^ 0x7465646279746573ULL;

    const size_t full = n - (n % 8);
    for (size_t i = 0; i < full; i += 8)
    {
        const uint64_t m = load64le(in + i);
        v3 ^= m;
        sipround(v0, v1, v2, v3);
        sipround(v0, v1, v2, v3);
        v0 ^= m;
    }

    uint64_t b = uint64_t(n) << 56;
    for (size_t i = full; i < n; ++i)
        b |= uint64_t(in[i]) << (8 * (i - full));
    v3 ^= b;
    sipround(v0, v1, v2, v3);
    sipround(v0, v1, v2, v3);
    v0 ^= b;

    v2 ^= 0xff;
    for (int i = 0; i < 4; ++i)
        sipround(v0, v1, v2, v3);
    return v0 ^ v1 ^ v2 ^ v3;
}

// Constant-time comparison of two group ids (no early-out) to avoid timing side
// channels on the 256-byte id.
bool srt::SrtlaRec::ctEqual(const uint8_t* a, const uint8_t* b, size_t n)
{
    uint8_t diff = 0;
    for (size_t i = 0; i < n; ++i)
        diff |= uint8_t(a[i] ^ b[i]);
    return diff == 0;
}

bool srt::SrtlaRec::fillRandom(uint8_t* out, size_t n)
{
    // CSPRNG for the server half of the group id.
#if HAVE_CXX11
    static std::random_device rd;
    size_t i = 0;
    while (i < n)
    {
        uint32_t r = rd();
        for (int b = 0; b < 4 && i < n; ++b, ++i)
            out[i] = uint8_t(r >> (8 * b));
    }
    return true;
#else
    const int fd = ::open("/dev/urandom", O_RDONLY);
    if (fd < 0)
        return false;
    size_t got = 0;
    while (got < n)
    {
        const ssize_t r = ::read(fd, out + got, n - got);
        if (r <= 0)
            break;
        got += size_t(r);
    }
    ::close(fd);
    return got == n;
#endif
}

// Two addresses count as one source when they share the IPv4 address, or the /64 prefix
// of a native IPv6 address (one subscriber usually holds a whole /64).
bool srt::SrtlaRec::sameSource(const sockaddr_any& a, const sockaddr_any& b)
{
    if (a.family() != b.family())
        return false;
    if (a.family() == AF_INET)
        return a.sin.sin_addr.s_addr == b.sin.sin_addr.s_addr;
    if (a.family() != AF_INET6)
        return false;
    const bool mapped = IN6_IS_ADDR_V4MAPPED(&a.sin6.sin6_addr) || IN6_IS_ADDR_V4MAPPED(&b.sin6.sin6_addr);
    return memcmp(&a.sin6.sin6_addr, &b.sin6.sin6_addr, mapped ? 16 : 8) == 0;
}

// --------------------------------------------------------------------------
// Lookups
// --------------------------------------------------------------------------

srt::SrtlaRec::LinkRef srt::SrtlaRec::findLink(const sockaddr_any& src)
{
    std::map<sockaddr_any, LinkRef, AddrLess>::iterator it = m_LinkMap.find(src);
    if (it == m_LinkMap.end())
        return LinkRef();
    return it->second;
}

srt::SrtlaRec::Group* srt::SrtlaRec::findGroupById(const uint8_t* full_id)
{
    Group* found = NULL;
    for (std::list<Group>::iterator g = m_Groups.begin(); g != m_Groups.end(); ++g)
    {
        // Constant-time over each candidate; do not early-out on the first match
        // either, to keep the number of comparisons independent of position.
        if (ctEqual(g->id, full_id, SRTLA_ID_LEN))
            found = &*g;
    }
    return found;
}

srt::SrtlaRec::Group* srt::SrtlaRec::findGroupByEgress(const sockaddr_any& peer)
{
    std::map<sockaddr_any, Group*, AddrLess>::iterator it = m_EgressMap.find(peer);
    if (it == m_EgressMap.end())
        return NULL;
    return it->second;
}

// A "ghost" creator: a group that this src created via REG1 but which has no links
// yet and has never carried data. Used to make a retransmitted REG1 idempotent.
srt::SrtlaRec::Group* srt::SrtlaRec::findGhostCreator(const sockaddr_any& src)
{
    for (std::list<Group>::iterator g = m_Groups.begin(); g != m_Groups.end(); ++g)
    {
        if (g->links.empty() && !g->data_seen && g->has_last_addr && g->last_addr == src)
            return &*g;
    }
    return NULL;
}

// --------------------------------------------------------------------------
// Feedback senders (SRTLA-native, raw wire bytes)
// --------------------------------------------------------------------------

void srt::SrtlaRec::sendReg2(const sockaddr_any& dst, const Group& g)
{
    uint8_t buf[REG_LEN];
    store_be16(buf, T_REG2);
    memcpy(buf + 2, g.id, SRTLA_ID_LEN);
    m_pChannel->sendtoRaw(dst, (const char*)buf, REG_LEN);
}

void srt::SrtlaRec::sendReg3(const sockaddr_any& dst)
{
    sendShort(dst, T_REG3);
}

// Short control packet: 2-byte type zero-padded to MIN_PAD (32) bytes.
void srt::SrtlaRec::sendShort(const sockaddr_any& dst, uint16_t type)
{
    uint8_t buf[MIN_PAD];
    memset(buf, 0, sizeof buf);
    store_be16(buf, type);
    m_pChannel->sendtoRaw(dst, (const char*)buf, MIN_PAD);
}

void srt::SrtlaRec::sendKeepalive(const sockaddr_any& dst)
{
    sendShort(dst, T_KEEPALIVE);
}

// SRTLA ACK: 44 bytes = header word 0x91000000 followed by 10 acked
// SRT data sequence numbers (big-endian, as received).
void srt::SrtlaRec::sendSrtlaAck(const sockaddr_any& dst, Link& l)
{
    if (l.ack_count <= 0)
        return;

    // Variable-length ACK: header word + one word per pending SN.
    uint8_t buf[SRTLA_ACK_LEN];
    store_be32(buf, uint32_t(T_SRTLA_ACK) << 16); // 0x91000000
    const int n = l.ack_count;
    for (int i = 0; i < n; ++i)
        store_be32(buf + 4 + std::ptrdiff_t(4) * i, l.ack_log[i]);
    m_pChannel->sendtoRaw(dst, (const char*)buf, 4 + 4 * (size_t)n);
    l.ack_count = 0;
}

// Echo a received keepalive verbatim, padded to at least MIN_PAD.
void srt::SrtlaRec::echoKeepalive(const sockaddr_any& dst, CPacket& pkt)
{
    uint8_t buf[1500];
    memset(buf, 0, sizeof buf);
    size_t len = rebuildWire(pkt, buf, sizeof buf);
    if (len == 0)
    {
        // Datagram too short to reconstruct (channel length underflow) or oversized:
        // the payload is opaque, so a minimal padded keepalive is an equivalent reply.
        sendKeepalive(dst);
        return;
    }
    if (len < MIN_PAD)
        len = MIN_PAD;
    m_pChannel->sendtoRaw(dst, (const char*)buf, len);
}

// --------------------------------------------------------------------------
// Registration state machine
// --------------------------------------------------------------------------

void srt::SrtlaRec::handleReg1(const sockaddr_any& src, const uint8_t* wire)
{
    // Rule 1: a source already registered as a link may not (re-)REG1.
    if (findLink(src).valid())
    {
        HLOGC(cnlog.Debug, log << "SRTLA REG1 from already-registered link " << src.str() << " -> REG_ERR");
        sendShort(src, T_REG_ERR);
        return;
    }

    // Idempotent retransmit: this src already created a still-empty group. Reuse it.
    if (Group* ghost = findGhostCreator(src))
    {
        HLOGC(cnlog.Debug, log << "SRTLA REG1 retransmit from " << src.str() << " -> resend REG2");
        sendReg2(src, *ghost);
        return;
    }

    // Rule 2: a source keeps at most MAX_UNBOUND_PER_SRC groups that carry no connection;
    // a further REG1 replaces its own oldest one. Registering groups that never connect
    // therefore cannot fill the table from a single address.
    {
        std::list<Group>::iterator oldest = m_Groups.end();
        size_t                     count  = 0;
        for (std::list<Group>::iterator g = m_Groups.begin(); g != m_Groups.end(); ++g)
        {
            if (g->bound || !sameSource(g->creator, src))
                continue;
            ++count;
            if (oldest == m_Groups.end() || g->created_at < oldest->created_at)
                oldest = g;
        }
        if (count >= MAX_UNBOUND_PER_SRC)
        {
            HLOGC(cnlog.Debug, log << "SRTLA REG1 from " << src.str() << ": " << count
                                   << " groups without a connection from this source, replacing the oldest");
            removeGroup(oldest);
        }
    }

    // Rule 3: table full — try to evict the oldest ghost group.
    if (m_Groups.size() >= MAX_GROUPS)
    {
        std::list<Group>::iterator victim = m_Groups.end();
        for (std::list<Group>::iterator g = m_Groups.begin(); g != m_Groups.end(); ++g)
        {
            if (g->links.empty() && !g->data_seen)
            {
                if (victim == m_Groups.end() || g->created_at < victim->created_at)
                    victim = g;
            }
        }
        if (victim == m_Groups.end())
        {
            const time_point now = steady_clock::now();
            if (is_zero(m_LastFullLog) || count_milliseconds(now - m_LastFullLog) >= FULL_LOG_PERIOD_MS)
            {
                m_LastFullLog = now;
                LOGC(cnlog.Warn, log << "SRTLA: group table full (" << m_Groups.size()
                                     << " groups), refusing new registrations");
            }
            sendShort(src, T_REG_ERR);
            return;
        }
        removeGroup(victim);
    }

    // Rule 4-6: create the group, mint the server half, reply REG2.
    uint8_t server_half[SRTLA_ID_HALF];
    if (!fillRandom(server_half, SRTLA_ID_HALF))
    {
        LOGC(cnlog.Error, log << "SRTLA REG1 from " << src.str() << ": no random source -> REG_ERR");
        sendShort(src, T_REG_ERR);
        return;
    }
    m_Groups.push_back(Group());
    Group& g = m_Groups.back();
    memcpy(g.id, wire + 2, SRTLA_ID_HALF);                         // client half [0..127]
    memcpy(g.id + SRTLA_ID_HALF, server_half, SRTLA_ID_HALF);      // server half [128..255]
    g.created_at    = steady_clock::now();
    g.unbound_since = g.created_at;
    g.creator       = src;
    g.last_addr     = src;
    g.has_last_addr = true;

    HLOGC(cnlog.Debug, log << "SRTLA REG1 from " << src.str() << " -> new group, REG2 (groups=" << m_Groups.size() << ")");
    sendReg2(src, g);
}

void srt::SrtlaRec::handleReg2(const sockaddr_any& src, const uint8_t* wire)
{
    const uint8_t* full_id = wire + 2;

    Group* g = findGroupById(full_id);
    if (!g)
    {
        HLOGC(cnlog.Debug, log << "SRTLA REG2 from " << src.str() << ": unknown group -> REG_NGP");
        sendShort(src, T_REG_NGP);
        return;
    }

    // If this address already belongs to a different group, reject.
    LinkRef existing = findLink(src);
    if (existing.valid() && existing.g != g)
    {
        HLOGC(cnlog.Debug, log << "SRTLA REG2 from " << src.str() << ": addr in other group -> REG_ERR");
        sendShort(src, T_REG_ERR);
        return;
    }

    // Idempotent: already a link in this group -> just re-ack.
    if (existing.valid() && existing.g == g)
    {
        sendReg3(src);
        return;
    }

    if (g->links.size() >= MAX_CONNS_PER_GROUP)
    {
        HLOGC(cnlog.Debug, log << "SRTLA REG2 from " << src.str() << ": group full -> REG_ERR");
        sendShort(src, T_REG_ERR);
        return;
    }

    // Create the link.
    const time_point now = steady_clock::now();
    g->links.push_back(Link());
    Link& l         = g->links.back();
    l.addr          = src;
    l.last_rcvd     = now;
    l.established   = now;
    l.last_keepalive = now;
    l.connectionId  = linkId(src);
    g->last_addr     = src;
    g->has_last_addr = true;

    m_LinkMap[src] = LinkRef(g, &l);

    HLOGC(cnlog.Debug, log << "SRTLA REG2 from " << src.str() << " -> link joined (links=" << g->links.size()
                           << ") REG3");
    sendReg3(src);
}

// --------------------------------------------------------------------------
// Accounting helpers
// --------------------------------------------------------------------------

bool srt::SrtlaRec::trackSn(Group& g, int32_t sn)
{
    std::vector<bool>& win = g.sn_window;
    if (!g.sn_valid)
    {
        g.sn_valid = true;
        g.sn_max   = sn;
        std::fill(win.begin(), win.end(), false);
        win[sn & SN_WINDOW_MASK] = true;
        return true;
    }

    const int32_t diff = (sn - g.sn_max) & 0x7FFFFFFF;
    if (diff == 0)
        return false; // duplicate of current max

    if (diff < 0x40000000)
    {
        // sn is ahead of the window base: advance, clearing vacated slots.
        if (diff >= SN_WINDOW_SIZE)
        {
            std::fill(win.begin(), win.end(), false);
        }
        else
        {
            // Clear the vacated slots sn_max+1 .. sn_max+diff as at most two ranges; a
            // per-slot loop costs up to 65,535 steps per packet under m_Lock.
            const int32_t start = (g.sn_max + 1) & SN_WINDOW_MASK;
            const int32_t head  = std::min(diff, SN_WINDOW_SIZE - start);
            std::fill(win.begin() + start, win.begin() + (start + head), false);
            std::fill(win.begin(), win.begin() + (diff - head), false);
        }
        g.sn_max                 = sn;
        win[sn & SN_WINDOW_MASK] = true;
        return true;
    }

    // sn is behind the base (older / retransmission).
    const uint32_t back = uint32_t((g.sn_max - sn) & 0x7FFFFFFF);
    if (back >= uint32_t(SN_WINDOW_SIZE))
        return false; // too old to tell — treat as retransmission
    if (win[sn & SN_WINDOW_MASK])
        return false; // already seen
    win[sn & SN_WINDOW_MASK] = true;
    return true;
}

// --------------------------------------------------------------------------
// Ingress
// --------------------------------------------------------------------------

srt::SrtlaRec::Ingress srt::SrtlaRec::onIngress(const sockaddr_any& src, CUnit* unit)
{
    CPacket&       pkt   = unit->m_Packet;
    const uint16_t T     = peekType(pkt);
    const size_t   plen  = pkt.getLength();
    // A keepalive shorter than the header arrives zero-padded to 16 bytes (CChannel::recvfrom).
    // Any other length is rejected there; the guard stays for an out-of-range length.
    const bool     valid_len = plen <= 65535;
    const size_t   total     = valid_len ? plen + 16 : 0;

    ScopedLock lock(m_Lock);
    const time_point now = steady_clock::now();

    // 1. Registration (never reaches a CUDT).
    if (T == T_REG1)
    {
        if (total == REG_LEN)
        {
            uint8_t wire[REG_LEN];
            if (rebuildWire(pkt, wire, sizeof wire) == REG_LEN)
                handleReg1(src, wire);
        }
        return SRTLA_DROP;
    }
    if (T == T_REG2)
    {
        if (total == REG_LEN)
        {
            uint8_t wire[REG_LEN];
            if (rebuildWire(pkt, wire, sizeof wire) == REG_LEN)
                handleReg2(src, wire);
        }
        return SRTLA_DROP;
    }

    // 2. Membership: only registered links may send non-registration traffic.
    LinkRef ref = findLink(src);
    if (!ref.valid())
        return SRTLA_DROP;
    Group* g = ref.g;
    Link*  l = ref.l;

    // 3. Liveness / recovery.
    if (count_milliseconds(now - l->last_rcvd) > LINK_IDLE_MS && !l->recovering)
    {
        l->recovering     = true;
        l->recovery_start = now;
        l->last_keepalive = now;
    }
    l->last_rcvd = now;

    // Decay the rate accumulators to 'now', then add this packet's wire bytes. unique_acc
    // is decayed here and topped up for new data packets below.
    if (valid_len)
    {
        double decay = 0.0;
        if (l->rate_init)
        {
            const double dt = double(count_microseconds(now - l->rate_last)) * EWMA_INV_TAU;
            decay = dt >= 1.0 ? 0.0 : 1.0 - dt;
        }
        l->rate_init  = true;
        l->recv_acc   = l->recv_acc * decay + double(total);
        l->unique_acc = l->unique_acc * decay;
        l->rate_last  = now;
    }

    // 4. Keepalive: echo verbatim.
    if (T == T_KEEPALIVE)
    {
        echoKeepalive(src, pkt);
        return SRTLA_DROP;
    }

    // Any other SRTLA-native control (0x9xxx / 0xAxxx) is never SRT: consume it.
    // 0xFFFF is SRT's extended control (key material refresh among others).
    if (T >= 0x9000 && T != T_SRT_EXT)
        return SRTLA_DROP;

    // 5. SRT traffic (data or SRT control) from a registered link.
    if (!valid_len || total < SRT_MIN_LEN)
        return SRTLA_DROP;

    // Only to a listener (id 0, handshake) or to the connection bound to this link's group.
    const SRTSOCKET dst = SRTSOCKET(pkt.getHeader()[SRT_PH_ID]);
    if (dst != 0 && !(g->bound && dst == g->socket_id))
        return SRTLA_DROP;

    g->last_addr     = src;
    g->has_last_addr = true;
    g->data_seen     = true;

    const uint32_t w0 = pkt.getHeader()[SRT_PH_SEQNO];
    if ((w0 & 0x80000000u) == 0) // SRT data packet
    {
        // Count first-seen (group-wide) sequence numbers as unique. First-seen tracking,
        // not the rexmit flag: a retransmit the receiver never got is still new.
        const int32_t sn     = int32_t(w0 & 0x7FFFFFFF);
        // Accounting covers the bound connection only.
        const bool    ours   = dst != 0;
        const bool    is_new = ours && trackSn(*g, sn);
        // A retransmission carries the original packet's timestamp, so it would measure the age
        // of the loss, not the link: under 20 % loss that inflated the spread to seconds and
        // pinned the hold at its cap. Retransmissions count as unique data but not as transit samples.
        const bool    rexmit = (pkt.getHeader()[SRT_PH_MSGNO] & MSGNO_REXMIT::mask) != 0;
        if (is_new)
            l->unique_acc += double(total); // wire bytes, same basis as recv_acc (decayed above)
        if (is_new && !rexmit)
        {
            // Relative one-way transit (new original packets only). rel = (arrival - arrival_ref)
            // - (sender_ts - ts_ref); the sender clock offset cancels. Sender timestamp
            // unwrapped with signed 32-bit deltas (wrap- and reorder-safe).
            const uint32_t sender_ts = pkt.getHeader()[SRT_PH_TIMESTAMP];
            if (!g->ts_init)
            {
                g->ts_init       = true;
                g->ts_last_raw   = sender_ts;
                g->sender_ts_acc = 0;
                g->arrival_ref   = now;
            }
            else
            {
                g->sender_ts_acc += int32_t(sender_ts - g->ts_last_raw);
                g->ts_last_raw    = sender_ts;
            }
            const int64_t rel = count_microseconds(now - g->arrival_ref) - g->sender_ts_acc;

            // Transit EWMA (time-weighted) → RTT anchor. Jitter EWMA (RFC 3550).
            if (!l->transit_valid)
            {
                l->transit_ewma  = double(rel);
                l->transit_valid = true;
            }
            else
            {
                double a = double(count_microseconds(now - l->last_transit)) * EWMA_INV_TAU;
                if (a > 1.0)
                    a = 1.0;
                l->transit_ewma += (double(rel) - l->transit_ewma) * a;
            }
            l->last_transit = now;

            if (l->have_prev_transit)
            {
                const int64_t d  = rel - l->prev_transit;
                const double  ad = double(d < 0 ? -d : d);
                l->jitter_ewma += (ad - l->jitter_ewma) / 16.0; // RFC 3550
            }
            l->prev_transit      = rel;
            l->have_prev_transit = true;
        }

        if (l->ack_count == 0)
            l->ack_first_pending = now;
        l->ack_log[l->ack_count++] = uint32_t(sn);
        // Flush on a full batch or when the oldest pending entry has aged out.
        if (l->ack_count >= RECV_ACK_INT
                || count_microseconds(now - l->ack_first_pending) >= ACK_FLUSH_US)
        {
            sendSrtlaAck(src, *l);
        }
    }

    return SRTLA_PASS; // let the worker dispatch it to the bound CUDT
}

// --------------------------------------------------------------------------
// Egress
// --------------------------------------------------------------------------

bool srt::SrtlaRec::onEgress(const sockaddr_any& peer, CPacket& pkt, const sockaddr_any& src)
{
    ScopedLock lock(m_Lock);

    Group* g = findGroupByEgress(peer);
    if (!g)
        return false; // not an SRTLA group destination: caller sends normally

    if (g->links.empty())
    {
        // Registration gone but the CUDT still alive: fall back to its peer address.
        m_pChannel->sendto(peer, pkt, src);
        return true;
    }

    if (pkt.isControl())
    {
        const UDTMessageType mt = pkt.getType();

        if (mt == UMSG_ACK)
        {
            // Every link: the sender rebuilds its per-link in-flight counts from these.
            for (std::list<Link>::iterator it = g->links.begin(); it != g->links.end(); ++it)
                m_pChannel->sendto(it->addr, pkt, src);
            return true;
        }

        if (mt == UMSG_LOSSREPORT)
        {
            // NAK_FANOUT links only, starting with the one that most recently delivered.
            size_t sent = 0;
            for (std::list<Link>::iterator it = g->links.begin(); it != g->links.end(); ++it)
            {
                if (g->has_last_addr && it->addr == g->last_addr)
                {
                    m_pChannel->sendto(it->addr, pkt, src);
                    ++sent;
                    break;
                }
            }
            for (std::list<Link>::iterator it = g->links.begin();
                 it != g->links.end() && sent < NAK_FANOUT; ++it)
            {
                if (g->has_last_addr && it->addr == g->last_addr)
                    continue;
                m_pChannel->sendto(it->addr, pkt, src);
                ++sent;
            }
            return true;
        }
    }

    // Everything else goes over the most recently active link.
    m_pChannel->sendto(g->has_last_addr ? g->last_addr : peer, pkt, src);
    return true;
}

// --------------------------------------------------------------------------
// Binding
// --------------------------------------------------------------------------

void srt::SrtlaRec::bindGroup(const sockaddr_any& peer, CUDT* u)
{
    ScopedLock lock(m_Lock);

    LinkRef ref = findLink(peer);
    if (!ref.valid())
    {
        // The connecting address is not a registered SRTLA link; leave it to the
        // normal SRT path (should not happen for an SRTLA listener).
        HLOGC(cnlog.Debug, log << "SRTLA bindGroup: peer " << peer.str() << " is not a registered link");
        return;
    }

    Group* g = ref.g;
    // A new connection on a surviving group (the sender's SRT reconnected while its links
    // stayed registered) starts a new sequence-number and timestamp space. Accounting kept
    // from the previous one would class its packets as old: per-link bitrate stuck at 0,
    // transit and jitter frozen or offset by the restarted sender clock.
    if (g->socket_id != u->socketID())
        resetAccounting(*g);
    g->socket_id   = u->socketID();
    g->bound       = true;
    if (!g->has_last_addr)
    {
        g->last_addr     = peer;
        g->has_last_addr = true;
    }
    m_EgressMap[peer] = g;

    HLOGC(cnlog.Debug, log << "SRTLA bindGroup: peer " << peer.str() << " -> CUDT @" << u->socketID());
}

void srt::SrtlaRec::unbindSocket(SRTSOCKET socket_id)
{
    ScopedLock lock(m_Lock);

    for (std::list<Group>::iterator g = m_Groups.begin(); g != m_Groups.end(); ++g)
    {
        if (g->bound && g->socket_id == socket_id)
        {
            HLOGC(cnlog.Debug, log << "SRTLA unbindSocket: @" << socket_id << " gone, group released");
            g->bound         = false;
            g->socket_id     = SRT_INVALID_SOCK;
            g->unbound_since = steady_clock::now();
        }
    }
}

void srt::SrtlaRec::resetAccounting(Group& g)
{
    g.sn_valid = false; // trackSn clears the window on the next packet
    g.ts_init  = false;
    for (std::list<Link>::iterator it = g.links.begin(); it != g.links.end(); ++it)
    {
        it->unique_acc        = 0.0;
        it->transit_ewma      = 0.0;
        it->transit_valid     = false;
        it->jitter_ewma       = 0.0;
        it->have_prev_transit = false;
    }
}

// --------------------------------------------------------------------------
// Periodic: timeouts, recovery keepalives, per-second stats
// --------------------------------------------------------------------------

void srt::SrtlaRec::onPeriodic(const time_point& now)
{
    ScopedLock lock(m_Lock);

    if (!m_HaveTimers)
    {
        m_LastCleanup  = now;
        m_LastLinkPass = now;
        m_HaveTimers   = true;
        return;
    }

    // Flush aged partial SRTLA-ACK batches (covers links that went quiet). Throttled:
    // the pass is O(groups x links) and the receive worker reaches it once per datagram.
    if (count_microseconds(now - m_LastLinkPass) >= LINK_PASS_US)
    {
        m_LastLinkPass = now;

        for (std::list<Group>::iterator g = m_Groups.begin(); g != m_Groups.end(); ++g)
        {
            for (std::list<Link>::iterator it = g->links.begin(); it != g->links.end(); ++it)
            {
                if (it->ack_count > 0 && count_microseconds(now - it->ack_first_pending) >= ACK_FLUSH_US)
                    sendSrtlaAck(it->addr, *it);

                if (it->recovering)
                {
                    if (count_milliseconds(now - it->recovery_start) >= RECOVERY_MS)
                    {
                        it->recovering = false;
                    }
                    else if (count_milliseconds(now - it->last_keepalive) >= KEEPALIVE_PERIOD_MS)
                    {
                        sendKeepalive(it->addr);
                        it->last_keepalive = now;
                    }
                }
            }
        }
    }

    if (count_milliseconds(now - m_LastCleanup) >= CLEANUP_PERIOD_MS)
    {
        doCleanup(now);
        m_LastCleanup = now;
    }
}

void srt::SrtlaRec::removeGroup(std::list<Group>::iterator git)
{
    for (std::list<Link>::iterator it = git->links.begin(); it != git->links.end(); ++it)
        m_LinkMap.erase(it->addr);

    // Erase every egress mapping that points at this group.
    for (std::map<sockaddr_any, Group*, AddrLess>::iterator e = m_EgressMap.begin();
         e != m_EgressMap.end();)
    {
        if (e->second == &*git)
            m_EgressMap.erase(e++);
        else
            ++e;
    }

    m_Groups.erase(git);
}

void srt::SrtlaRec::doCleanup(const time_point& now)
{
    for (std::list<Group>::iterator g = m_Groups.begin(); g != m_Groups.end();)
    {
        for (std::list<Link>::iterator it = g->links.begin(); it != g->links.end();)
        {
            if (count_milliseconds(now - it->last_rcvd) > LINK_TIMEOUT_MS)
            {
                HLOGC(cnlog.Debug, log << "SRTLA link timeout " << it->addr.str());
                m_LinkMap.erase(it->addr);
                it = g->links.erase(it);
            }
            else
            {
                ++it;
            }
        }

        // Remove empty groups past the initial grace period (GROUP_TIMEOUT 4 s). A group bound
        // to a live connection stays: when every link drops at once (all modems out for a few
        // seconds) the sender re-registers with REG2 and the same group id, and must find the
        // group again rather than get REG_NGP while its SRT connection is still up.
        // A group without a connection is also removed after UNBOUND_TIMEOUT_MS, even while
        // its links stay alive: otherwise keepalives alone would hold its slot for good.
        const bool empty_expired   = g->links.empty() && !g->bound && count_milliseconds(now - g->created_at) > 4000;
        const bool unbound_expired = !g->bound && count_milliseconds(now - g->unbound_since) > UNBOUND_TIMEOUT_MS;
        if (empty_expired || unbound_expired)
        {
            HLOGC(cnlog.Debug, log << "SRTLA group timeout (" << (empty_expired ? "empty" : "no connection") << ")");
            std::list<Group>::iterator dead = g++;
            removeGroup(dead);
        }
        else
        {
            ++g;
        }
    }
}

uint32_t srt::SrtlaRec::holdSteadyUs(SRTSOCKET socket_id)
{
    ScopedLock lock(m_Lock);

    Group* grp = NULL;
    for (std::list<Group>::iterator g = m_Groups.begin(); g != m_Groups.end(); ++g)
    {
        if (g->bound && g->socket_id == socket_id)
        {
            grp = &*g;
            break;
        }
    }
    if (!grp)
        return 0;

    const time_point now = steady_clock::now();

    std::vector<double> transit, jitter;
    for (std::list<Link>::iterator it = grp->links.begin(); it != grp->links.end(); ++it)
    {
        // transit_ewma only advances on arriving data, so a stale one is not a current
        // measurement and must not widen the spread.
        if (!it->transit_valid || count_microseconds(now - it->last_transit) > LINK_FRESH_US)
            continue;
        transit.push_back(it->transit_ewma);
        jitter.push_back(it->jitter_ewma);
    }
    if (transit.empty())
        return 0;
    // The slowest link the hold waits for: a link that is late by more than the cap is not
    // covered and gets starved by the sender's own loss penalties, links inside it stay in the
    // bond. (A median-of-links policy was measured end to end and rejected.)
    const double tmin = *std::min_element(transit.begin(), transit.end());
    const double tmax = *std::max_element(transit.begin(), transit.end());
    const double jmax = *std::max_element(jitter.begin(), jitter.end());
    double hold = (tmax - tmin) + 4.0 * jmax;
    HLOGC(qrlog.Debug, log << "SRTLA hold: " << transit.size() << " fresh links, spread " << ((tmax - tmin) / 1000.0)
            << " ms, jitter " << (jmax / 1000.0) << " ms -> steady " << (hold / 1000.0) << " ms");
    if (hold < 0.0)
        hold = 0.0;
    if (hold > 10e6)
        hold = 10e6;
    return (uint32_t)hold;
}

// Fill @a out with the group's live per-link EWMA values (read fresh); rates get a
// read-time decay so they are current at this instant.
bool srt::SrtlaRec::fillStats(SRTSOCKET socket_id, SRT_SRTLA_STATS* out)
{
    ScopedLock lock(m_Lock);

    memset(out, 0, sizeof *out);
    out->version = 2;

    Group* grp = NULL;
    for (std::list<Group>::iterator g = m_Groups.begin(); g != m_Groups.end(); ++g)
    {
        if (g->bound && g->socket_id == socket_id)
        {
            grp = &*g;
            break;
        }
    }
    if (!grp)
        return false;

    const time_point now = steady_clock::now();
    out->valid = 1;
    out->nowMs = uint64_t(count_milliseconds(now.time_since_epoch()));

    int i = 0;
    for (std::list<Link>::iterator it = grp->links.begin();
         it != grp->links.end() && i < SRT_SRTLA_MAX_PEERS; ++it, ++i)
    {
        double decay = 0.0;
        if (it->rate_init)
        {
            const double dt = double(count_microseconds(now - it->rate_last)) * EWMA_INV_TAU;
            decay = dt >= 1.0 ? 0.0 : 1.0 - dt;
        }
        out->peers[i].connectionId   = it->connectionId;
        out->peers[i].kbpsRecvRate   = uint32_t(it->recv_acc   * decay * 8.0 / 1000.0);
        out->peers[i].kbpsRecvUnique = uint32_t(it->unique_acc * decay * 8.0 / 1000.0);
        out->peers[i].transitUs      = int32_t(it->transit_ewma);
        out->peers[i].usJitter       = uint32_t(it->jitter_ewma);
        out->peers[i].establishedMs  = uint64_t(count_milliseconds(it->established.time_since_epoch()));
    }
    out->numPeers = uint8_t(i);
    return true;
}
