// Servers on this PC for requests that are to fail, in ways the real ones never should, or to be answered.
#pragma once

#include <winsock2.h>
#include <winhttp.h>

#include <stdexcept>
#include <string_view>
#include <thread>

enum class Server {
    Silent,       // Takes the connection and never answers
    BodyDrip,     // One byte of the body every 300 ms, without an end
    HeadersDrip,  // One byte of the headers every 300 ms, for 10 s
    Answers,      // After 10 ms
};

// Listens on a free port of this PC.
static SOCKET Listen(INTERNET_PORT& port) {
    SOCKET listener = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int size = sizeof(address);
    if (bind(listener, reinterpret_cast<sockaddr*>(&address), size) || listen(listener, SOMAXCONN) ||
        getsockname(listener, reinterpret_cast<sockaddr*>(&address), &size)) {
        throw std::runtime_error("Cannot serve on this PC");
    }
    port = ntohs(address.sin_port);
    return listener;
}

// Serves on a port of its own until the process ends.
static INTERNET_PORT Serve(Server kind) {
    INTERNET_PORT port = 0;
    const SOCKET listener = Listen(port);
    std::thread([=] {
        for (;;) {
            const SOCKET client = accept(listener, nullptr, nullptr);
            if (client == INVALID_SOCKET) continue;
            std::thread([=] {
                auto put = [&](std::string_view text) { return send(client, text.data(), (int)text.size(), 0) > 0; };
                char request[8192];
                while (recv(client, request, sizeof(request), 0) > 0) {
                    if (kind == Server::Silent) continue;
                    if (kind == Server::BodyDrip) {
                        put("HTTP/1.1 200 OK\r\nContent-Length: 1000000\r\n\r\n");
                        while (put("x")) Sleep(300);
                    } else if (kind == Server::HeadersDrip) {
                        put("HTTP/1.1 200 OK\r\nX-Drip: ");
                        for (int i = 0; i < 33 && put("x"); i++) Sleep(300);
                    } else {
                        Sleep(10);
                        put("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 6\r\n\r\nanswer");
                    }
                    break;
                }
                closesocket(client);
            }).detach();
        }
    }).detach();
    return port;
}
