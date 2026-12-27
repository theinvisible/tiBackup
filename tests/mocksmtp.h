#ifndef MOCKSMTP_H
#define MOCKSMTP_H

#include <QByteArray>
#include <QList>
#include <QMutex>

#include <atomic>
#include <thread>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

// Minimal SMTP server on its own thread (Poco's client blocks the calling one).
// Handles one connection at a time and records what the client says.
class MockSmtp
{
public:
    enum class Mode {
        Plain,              // accepts everything, offers no STARTTLS
        Mute,               // accepts the connection, never says a word
        MuteAfterStartTls   // agrees to STARTTLS, then never answers the handshake
    };

    explicit MockSmtp(Mode mode = Mode::Plain) : m_mode(mode) {}
    ~MockSmtp()
    {
        m_stop = true;
        if(m_thread.joinable())
            m_thread.join();
        if(m_fd >= 0)
            ::close(m_fd);
    }

    bool start()
    {
        m_fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(a);
        if(::bind(m_fd, reinterpret_cast<sockaddr *>(&a), len) != 0 || ::listen(m_fd, 8) != 0 ||
           ::getsockname(m_fd, reinterpret_cast<sockaddr *>(&a), &len) != 0)
            return false;
        m_port = ntohs(a.sin_port);
        m_thread = std::thread([this] { serve(); });
        return true;
    }
    int port() const { return m_port; }

    QByteArray commands() { QMutexLocker l(&m_mutex); return m_commands; }
    QByteArray data()     { QMutexLocker l(&m_mutex); return m_data; }
    // Message with quoted-printable line breaks and escapes undone.
    QByteArray text()     { return data().replace("=\r\n", "").replace("=20", " ").replace("=3D", "="); }
    void clear()          { QMutexLocker l(&m_mutex); m_commands.clear(); m_data.clear(); }

private:
    bool readable(int fd)
    {
        while(!m_stop)
        {
            pollfd p{ fd, POLLIN, 0 };
            if(::poll(&p, 1, 50) > 0)
                return true;
        }
        return false;
    }
    void serve()
    {
        while(readable(m_fd))
        {
            const int c = ::accept4(m_fd, nullptr, nullptr, SOCK_CLOEXEC);
            if(c < 0)
                continue;
            talk(c);
            ::close(c);
        }
    }
    void talk(int c)
    {
        const auto say = [c](const char *s) { (void)!::send(c, s, strlen(s), MSG_NOSIGNAL); };
        bool mute = m_mode == Mode::Mute, inData = false;
        if(!mute)
            say("220 mock\r\n");
        QByteArray buf;
        char tmp[4096];
        while(readable(c))
        {
            const ssize_t n = ::recv(c, tmp, sizeof(tmp), 0);
            if(n <= 0)
                return;
            if(mute)
                continue;
            buf.append(tmp, n);
            for(qsizetype i; (i = buf.indexOf("\r\n")) >= 0;)
            {
                const QByteArray line = buf.left(i + 2);
                buf.remove(0, i + 2);
                if(inData)
                {
                    if(line == ".\r\n") { inData = false; say("250 ok\r\n"); continue; }
                    QMutexLocker l(&m_mutex);
                    m_data += line;
                    continue;
                }
                { QMutexLocker l(&m_mutex); m_commands += line; }
                const QByteArray cmd = line.toUpper();
                if(cmd.startsWith("DATA"))          { inData = true; say("354 go\r\n"); }
                else if(cmd.startsWith("STARTTLS"))
                {
                    if(m_mode == Mode::MuteAfterStartTls) { say("220 go\r\n"); mute = true; }
                    else say("502 not supported\r\n");
                }
                else if(cmd.startsWith("AUTH"))     say("334 VXNlcm5hbWU6\r\n");
                else if(cmd.startsWith("QUIT"))     say("221 bye\r\n");
                else                                say("250 ok\r\n");
            }
        }
    }

    Mode              m_mode;
    int               m_fd = -1;
    int               m_port = 0;
    std::atomic<bool> m_stop{ false };
    std::thread       m_thread;
    QMutex            m_mutex;
    QByteArray        m_commands, m_data;
};

#endif // MOCKSMTP_H
