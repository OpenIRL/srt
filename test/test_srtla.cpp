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

    bool registerLink()
    {
        uint8_t reg[REG_LEN] = {0x92, 0x00};
        for (size_t i = 0; i < ID_HALF; ++i)
            reg[2 + i] = uint8_t(i * 7 + 1);
        send(reg, sizeof reg);

        uint8_t in[1500];
        if (await(0x9201, in, sizeof in) != int(REG_LEN))
            return false;
        send(in, REG_LEN);
        return await(0x9202, in, sizeof in) >= 2;
    }

private:
    int         m_fd;
    sockaddr_in m_peer;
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
