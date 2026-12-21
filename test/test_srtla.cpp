#include <gtest/gtest.h>

#ifndef _WIN32

#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "test_env.h"
#include "srt.h"

namespace
{

const int    PORT     = 5251;
const size_t REG_LEN  = 258;
const size_t ID_HALF  = 128;
#ifdef SRT_ENABLE_ENCRYPTION
const char   PASS[]   = "correcthorsebattery";
#endif

sockaddr_in loopback(int port)
{
    sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family      = AF_INET;
    a.sin_port        = htons(uint16_t(port));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return a;
}

uint16_t wireType(const uint8_t* b) { return uint16_t((b[0] << 8) | b[1]); }

// Raw UDP socket that registers as one SRTLA link (REG1 -> REG2 -> REG3).
class Link
{
public:
    Link()
    {
        m_fd = socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in any = loopback(0);
        bind(m_fd, (sockaddr*)&any, sizeof any);
        timeval tv = {1, 0};
        setsockopt(m_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        m_peer = loopback(PORT);
    }
    ~Link() { closeFd(); }

    void closeFd()
    {
        if (m_fd != -1)
            ::close(m_fd);
        m_fd = -1;
    }

    int localPort() const
    {
        sockaddr_in a;
        socklen_t   len = sizeof a;
        getsockname(m_fd, (sockaddr*)&a, &len);
        return ntohs(a.sin_port);
    }

    void send(const uint8_t* b, size_t n) { sendto(m_fd, b, n, 0, (const sockaddr*)&m_peer, sizeof m_peer); }

    // Next datagram of the given type within the receive timeout; its length, or -1.
    int await(uint16_t type, uint8_t* out, size_t cap)
    {
        for (int i = 0; i < 32; ++i)
        {
            const ssize_t n = recv(m_fd, out, cap, 0);
            if (n < 0)
                return -1;
            if (n >= 2 && wireType(out) == type)
                return int(n);
        }
        return -1;
    }

    // A keepalive tagged so its echo can be told apart from keepalives the receiver sends itself.
    void sendTaggedKeepalive()
    {
        uint8_t ka[32] = {0x90, 0x00, 'e', 'c', 'h', 'o'};
        send(ka, sizeof ka);
    }

    bool awaitTaggedEcho()
    {
        uint8_t in[1500];
        for (int i = 0; i < 32; ++i)
        {
            const int n = await(0x9000, in, sizeof in);
            if (n < 0)
                return false;
            if (n >= 6 && memcmp(in + 2, "echo", 4) == 0)
                return true;
        }
        return false;
    }

    // Untagged keepalives received within the given time.
    int countKeepalives(std::chrono::milliseconds window)
    {
        const std::chrono::steady_clock::time_point end = std::chrono::steady_clock::now() + window;
        int count = 0;
        uint8_t in[1500];
        while (std::chrono::steady_clock::now() < end)
        {
            const ssize_t n = recv(m_fd, in, sizeof in, 0);
            if (n >= 2 && wireType(in) == 0x9000 && (n < 6 || memcmp(in + 2, "echo", 4) != 0))
                ++count;
        }
        return count;
    }

    void drain()
    {
        uint8_t in[1500];
        while (recv(m_fd, in, sizeof in, MSG_DONTWAIT) > 0)
        {
        }
    }

    bool registerLink()
    {
        uint8_t reg[REG_LEN] = {0x92, 0x00};
        for (size_t i = 0; i < ID_HALF; ++i)
            reg[2 + i] = uint8_t(i * 7 + 1);
        send(reg, sizeof reg);

        uint8_t in[1500];
        if (await(0x9201, in, sizeof in) != int(REG_LEN))
            return false;
        memcpy(m_reg2, in, REG_LEN);
        send(in, REG_LEN);
        return await(0x9202, in, sizeof in) >= 2;
    }

    // REG2 with the full id of the group @a other registered; the reply type, or 0.
    uint16_t joinGroupOf(const Link& other)
    {
        send(other.m_reg2, REG_LEN);
        uint8_t in[1500];
        for (int i = 0; i < 32; ++i)
        {
            const ssize_t n = recv(m_fd, in, sizeof in, 0);
            if (n < 0)
                return 0;
            if (n >= 2 && (wireType(in) == 0x9202 || wireType(in) == 0x9211 || wireType(in) == 0x9210))
                return wireType(in);
        }
        return 0;
    }

private:
    int         m_fd;
    sockaddr_in m_peer;
    uint8_t     m_reg2[REG_LEN];
};

class TestSrtla : public srt::Test
{
protected:
    void setup() override
    {
        m_listener = srt_create_socket();
        ASSERT_NE(m_listener, SRT_INVALID_SOCK);
        const int yes = 1;
        ASSERT_NE(srt_setsockflag(m_listener, SRTO_SRTLA, &yes, sizeof yes), SRT_ERROR);
    }

    void teardown() override { srt_close(m_listener); }

    void listen()
    {
        sockaddr_in a = loopback(PORT);
        ASSERT_NE(srt_bind(m_listener, (sockaddr*)&a, sizeof a), SRT_ERROR);
        ASSERT_NE(srt_listen(m_listener, 1), SRT_ERROR);
    }

    SRTSOCKET m_listener = SRT_INVALID_SOCK;
};

} // namespace

// The demux is created with the multiplexer at bind: the option cannot be set later.
TEST_F(TestSrtla, OptionRejectedAfterBind)
{
    SRTSOCKET s = srt_create_socket();
    ASSERT_NE(s, SRT_INVALID_SOCK);
    sockaddr_in a = loopback(PORT + 1);
    ASSERT_NE(srt_bind(s, (sockaddr*)&a, sizeof a), SRT_ERROR);
    const int yes = 1;
    EXPECT_EQ(srt_setsockflag(s, SRTO_SRTLA, &yes, sizeof yes), SRT_ERROR);
    srt_close(s);
}

TEST_F(TestSrtla, ShortKeepaliveIsAnswered)
{
    listen();
    Link link;
    ASSERT_TRUE(link.registerLink());

    // srtla_send sends 2-byte keepalives; others pad them.
    for (size_t len : {size_t(2), size_t(10), size_t(15), size_t(32)})
    {
        uint8_t ka[32] = {0x90, 0x00};
        link.send(ka, len);
        uint8_t in[1500];
        EXPECT_GE(link.await(0x9000, in, sizeof in), 2) << "keepalive of " << len << " bytes";
    }
}

// One source keeps at most four groups without a connection; a fifth REG1 replaces the oldest.
TEST_F(TestSrtla, SourceCapReplacesOldestUnboundGroup)
{
    listen();

    Link links[5];
    for (int i = 0; i < 5; ++i)
        ASSERT_TRUE(links[i].registerLink()) << "link " << i;

    links[0].drain();
    links[0].sendTaggedKeepalive();
    EXPECT_FALSE(links[0].awaitTaggedEcho()) << "oldest group kept";
    for (int i = 1; i < 5; ++i)
    {
        links[i].drain();
        links[i].sendTaggedKeepalive();
        EXPECT_TRUE(links[i].awaitTaggedEcho()) << "link " << i;
    }
}

// Keepalives alone do not hold a group that never carries a connection.
TEST_F(TestSrtla, UnboundGroupTimesOut)
{
    listen();
    Link link;
    ASSERT_TRUE(link.registerLink());

    // 30 s without a connection plus one 3 s cleanup period; the link itself stays alive.
    for (int i = 0; i < 17; ++i)
    {
        std::this_thread::sleep_for(std::chrono::seconds(2));
        uint8_t ka[2] = {0x90, 0x00};
        link.send(ka, sizeof ka);
    }
    link.drain();
    link.sendTaggedKeepalive();
    EXPECT_FALSE(link.awaitTaggedEcho());
}

// A link silent for longer than 4 s stays registered until 10 s; traffic returning in
// between starts recovery, during which the receiver sends a keepalive every second.
TEST_F(TestSrtla, IdleLinkRecovers)
{
    listen();
    Link link;
    ASSERT_TRUE(link.registerLink());

    std::this_thread::sleep_for(std::chrono::seconds(8));
    link.drain();
    link.sendTaggedKeepalive();
    ASSERT_TRUE(link.awaitTaggedEcho()) << "link removed after 8 s";

    EXPECT_GE(link.countKeepalives(std::chrono::milliseconds(4500)), 3);
}

TEST_F(TestSrtla, SilentLinkIsRemoved)
{
    listen();
    Link link;
    ASSERT_TRUE(link.registerLink());

    // Up to 10 s silence plus one 3 s cleanup period.
    std::this_thread::sleep_for(std::chrono::milliseconds(14500));
    link.drain();
    link.sendTaggedKeepalive();
    EXPECT_FALSE(link.awaitTaggedEcho());
}

// Unkeyed FNV-1a over IPv4 address and port, both in network order.
uint32_t plainFnv1a(const sockaddr_in& a)
{
    uint8_t b[6];
    memcpy(b, &a.sin_addr, 4);
    memcpy(b + 4, &a.sin_port, 2);
    uint32_t h = 0x811c9dc5u;
    for (size_t i = 0; i < sizeof b; ++i)
        h = (h ^ b[i]) * 0x01000193u;
    return h;
}

// The published connection id must not be computable from the link address alone.
TEST_F(TestSrtla, ConnectionIdIsKeyed)
{
    listen();

    int port = 0;
    {
        Link link;
        ASSERT_TRUE(link.registerLink());
        port = link.localPort();
    }
    SRTSOCKET caller = srt_create_socket();
    sockaddr_in local = loopback(port);
    ASSERT_NE(srt_bind(caller, (sockaddr*)&local, sizeof local), SRT_ERROR);
    sockaddr_in peer = loopback(PORT);
    ASSERT_NE(srt_connect(caller, (sockaddr*)&peer, sizeof peer), SRT_ERROR);
    SRTSOCKET accepted = srt_accept(m_listener, NULL, NULL);
    ASSERT_NE(accepted, SRT_INVALID_SOCK);

    SRT_SRTLA_STATS st;
    memset(&st, 0, sizeof st);
    ASSERT_NE(srt_srtla_stats(accepted, &st), SRT_ERROR);
    ASSERT_EQ(st.valid, 1);
    ASSERT_EQ(st.numPeers, 1);
    EXPECT_NE(st.peers[0].connectionId, plainFnv1a(local));

    srt_close(caller);
    srt_close(accepted);
}

// A link registered in another group must not reach this group's connection.
TEST_F(TestSrtla, OtherGroupCannotReachConnection)
{
    listen();

    int port = 0;
    {
        Link link;
        ASSERT_TRUE(link.registerLink());
        port = link.localPort();
    }
    SRTSOCKET caller = srt_create_socket();
    sockaddr_in local = loopback(port);
    ASSERT_NE(srt_bind(caller, (sockaddr*)&local, sizeof local), SRT_ERROR);
    sockaddr_in peer = loopback(PORT);
    ASSERT_NE(srt_connect(caller, (sockaddr*)&peer, sizeof peer), SRT_ERROR);
    SRTSOCKET accepted = srt_accept(m_listener, NULL, NULL);
    ASSERT_NE(accepted, SRT_INVALID_SOCK);

    SRT_TRACEBSTATS before;
    ASSERT_NE(srt_bstats(accepted, &before, 0), SRT_ERROR);

    Link other;
    ASSERT_TRUE(other.registerLink());
    // SRT data packets addressed to the accepted socket.
    uint8_t data[48] = {0, 0, 0, 5, 0xC0};
    const uint32_t id = htonl(uint32_t(accepted));
    memcpy(data + 12, &id, 4);
    for (int i = 0; i < 5; ++i)
        other.send(data, sizeof data);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    SRT_TRACEBSTATS after;
    ASSERT_NE(srt_bstats(accepted, &after, 0), SRT_ERROR);
    EXPECT_EQ(after.pktRecvTotal, before.pktRecvTotal);
    srt_close(caller);
    srt_close(accepted);
}

// A handshake rejected after the listen callback must not leave the group bound to the
// rejected socket: once its links are gone the group is released like any other.
TEST_F(TestSrtla, RejectedHandshakeReleasesGroup)
{
    listen();

    Link link;
    ASSERT_TRUE(link.registerLink());
    const int port = link.localPort();
    link.closeFd();

    // A live listener rejects a caller asking for the file congestion controller.
    SRTSOCKET caller = srt_create_socket();
    ASSERT_NE(caller, SRT_INVALID_SOCK);
    ASSERT_NE(srt_setsockflag(caller, SRTO_CONGESTION, "file", 4), SRT_ERROR);
    sockaddr_in local = loopback(port);
    ASSERT_NE(srt_bind(caller, (sockaddr*)&local, sizeof local), SRT_ERROR);
    sockaddr_in peer = loopback(PORT);
    EXPECT_EQ(srt_connect(caller, (sockaddr*)&peer, sizeof peer), SRT_ERROR);
    srt_close(caller);

    // Link timeout (10 s) plus one cleanup period (3 s).
    std::this_thread::sleep_for(std::chrono::milliseconds(14500));
    Link probe;
    EXPECT_EQ(probe.joinGroupOf(link), 0x9211) << "group still registered";
}

#ifdef SRT_ENABLE_ENCRYPTION
// The sender announces each new key in an extended control packet (type 0xFFFF).
TEST_F(TestSrtla, EncryptedStreamSurvivesKeyRefresh)
{
    ASSERT_NE(srt_setsockflag(m_listener, SRTO_PASSPHRASE, PASS, sizeof PASS - 1), SRT_ERROR);
    listen();

    int port = 0;
    {
        Link link;
        ASSERT_TRUE(link.registerLink());
        port = link.localPort();
    }

    SRTSOCKET caller = srt_create_socket();
    ASSERT_NE(caller, SRT_INVALID_SOCK);
    const int refresh = 1000, pre = 200;
    ASSERT_NE(srt_setsockflag(caller, SRTO_PASSPHRASE, PASS, sizeof PASS - 1), SRT_ERROR);
    ASSERT_NE(srt_setsockflag(caller, SRTO_KMREFRESHRATE, &refresh, sizeof refresh), SRT_ERROR);
    ASSERT_NE(srt_setsockflag(caller, SRTO_KMPREANNOUNCE, &pre, sizeof pre), SRT_ERROR);
    sockaddr_in local = loopback(port);
    ASSERT_NE(srt_bind(caller, (sockaddr*)&local, sizeof local), SRT_ERROR);
    sockaddr_in peer = loopback(PORT);
    ASSERT_NE(srt_connect(caller, (sockaddr*)&peer, sizeof peer), SRT_ERROR);

    SRTSOCKET accepted = srt_accept(m_listener, NULL, NULL);
    ASSERT_NE(accepted, SRT_INVALID_SOCK);
    const int timeout_ms = 2000;
    srt_setsockflag(accepted, SRTO_RCVTIMEO, &timeout_ms, sizeof timeout_ms);

    const int         total = 3500; // three key changes
    std::atomic<int>  good(0), wrong(0);
    std::thread rcv([&] {
        char buf[1500];
        for (;;)
        {
            const int n = srt_recvmsg(accepted, buf, sizeof buf);
            if (n <= 0)
                break;
            bool ok = n == 1316;
            for (int i = 0; ok && i < n; i += 188)
                ok = buf[i] == 0x47;
            (ok ? good : wrong)++;
            if (good + wrong == total)
                break;
        }
    });

    std::vector<char> msg(1316, 0x11);
    for (int i = 0; i < 1316; i += 188)
        msg[i] = 0x47;
    for (int i = 0; i < total; ++i)
    {
        ASSERT_EQ(srt_sendmsg2(caller, msg.data(), int(msg.size()), NULL), int(msg.size()));
        std::this_thread::sleep_for(std::chrono::microseconds(500));
    }
    rcv.join();

    SRT_TRACEBSTATS st;
    srt_bstats(accepted, &st, 0);
    EXPECT_EQ(wrong, 0);
    EXPECT_EQ(st.pktRcvUndecryptTotal, 0);
    EXPECT_GE(good, total * 99 / 100);

    srt_close(caller);
    srt_close(accepted);
}
#endif // SRT_ENABLE_ENCRYPTION

#endif // _WIN32
