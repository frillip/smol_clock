#ifndef NETWORKCLIENTSECURE_H_STUB
#define NETWORKCLIENTSECURE_H_STUB
#include "Arduino.h"
#include <vector>

// Which addresses answer, and what was tried.
extern std::vector<std::string> fake_reachable;
extern std::vector<std::string> fake_tried;
extern std::string fake_sni;
extern uint16_t fake_port;

// The server's side of a GET (net_http_get): the request it got, and the
// response it gives, fake_piece bytes per read (0: all), then closes if
// fake_server_closes (else stays silent).
extern std::string fake_request;
extern std::string fake_response;
extern size_t fake_piece;
extern bool fake_server_closes;
extern uint32_t fake_response_wait_ms; // before the first byte

// What a connect costs, in fake milliseconds: one that fails (a timeout),
// one that works (TCP and TLS). 0 unless a test sets them.
extern uint32_t fake_connect_fail_ms;
extern uint32_t fake_connect_ok_ms;

static inline bool fake_connect(const IPAddress &ip, uint16_t port)
{
    std::string address = ip.toString().c_str();
    fake_tried.push_back(address);
    fake_port = port;
    for (const std::string &reachable : fake_reachable)
        if (reachable == address)
        {
            fake_millis += fake_connect_ok_ms;
            return true;
        }
    fake_millis += fake_connect_fail_ms;
    return false;
}

class NetworkClient
{
  public:
    bool open = false; // connected() says so; a test may close it
    size_t sent = 0;   // of fake_response, read so far
    bool requested = false;
    uint32_t written_ms = 0;
    virtual ~NetworkClient() {}
    virtual uint8_t connected()
    {
        // Once all is read, the server's close is seen.
        if (open && fake_server_closes && requested && sent == fake_response.size())
            open = false;
        return open ? 1 : 0;
    }
    size_t write(const uint8_t *data, size_t length)
    {
        fake_request.assign((const char *)data, length);
        written_ms = fake_millis;
        sent = 0;
        requested = true;
        return length;
    }
    int available()
    {
        if (!open || fake_millis - written_ms < fake_response_wait_ms)
            return 0;
        size_t left = fake_response.size() - sent;
        return (int)(fake_piece != 0 && left > fake_piece ? fake_piece : left);
    }
    int read(uint8_t *data, size_t length)
    {
        size_t give = (size_t)available();
        if (give > length)
            give = length;
        memcpy(data, fake_response.data() + sent, give);
        sent += give;
        return (int)give;
    }
    void stop() { open = false; }
    IPAddress peer;
    IPAddress remoteIP() const { return peer; }
    int connect(IPAddress ip, uint16_t port, int32_t timeout)
    {
        (void)timeout;
        fake_sni = "";
        open = fake_connect(ip, port);
        return open ? 1 : 0;
    }
};

// The TLS error a failed secure connection leaves (lastError), 0 for none.
inline int fake_tls_error = 0;
inline std::string fake_tls_text;

class NetworkClientSecure : public NetworkClient
{
  public:
    int lastError(char *buf, const size_t size)
    {
        if (fake_tls_error == 0)
        {
            return 0;
        }
        snprintf(buf, size, "%s", fake_tls_text.c_str());
        return fake_tls_error;
    }
    void setConnectionTimeout(uint32_t ms) { (void)ms; }
    void setCACert(const char *ca) { (void)ca; }
    int connect(IPAddress ip, uint16_t port, const char *host, const char *ca, const char *cert,
                const char *key)
    {
        (void)ca;
        (void)cert;
        (void)key;
        fake_sni = host;
        open = fake_connect(ip, port);
        return open ? 1 : 0;
    }
};
#endif
