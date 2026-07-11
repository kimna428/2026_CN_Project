#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <ctime>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include <algorithm>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {
constexpr std::size_t MAX_CLIENTS = 64;
constexpr std::size_t MAX_LINE = 2048;
constexpr std::size_t MAX_NICK_CHARS = 20;
constexpr std::size_t MAX_MESSAGE = 1000;

/*
 * 소켓과 닉네임, 접속 시각을 한 객체에 보관하면 명령 처리 중 사용자를
 * 일관되게 찾을 수 있다. shared_ptr는 목록 복사 후 mutex를 놓아도 객체의
 * 수명을 보장하고, send_mutex는 같은 TCP 스트림에 여러 스레드의 줄이
 * 서로 섞이는 것을 막는다.
 */
struct ClientInfo {
    explicit ClientInfo(int fd) : socket(fd), connected_at(std::time(nullptr)) {}
    int socket;
    std::string nickname;
    std::time_t connected_at;
    bool active = true;                 // clients_mutex 또는 send_mutex 아래 접근
    std::mutex send_mutex;
};

std::vector<std::shared_ptr<ClientInfo>> clients;
std::mutex clients_mutex;

std::string trim(const std::string& s) {
    const auto first = s.find_first_not_of(" \t\r");
    if (first == std::string::npos) return "";
    return s.substr(first, s.find_last_not_of(" \t\r") - first + 1);
}

std::size_t utf8_length(const std::string& s) {
    return static_cast<std::size_t>(std::count_if(s.begin(), s.end(),
        [](unsigned char c) { return (c & 0xC0) != 0x80; }));
}

/* 모든 바이트를 보낼 때까지 반복한다. EINTR는 재시도하며 SIGPIPE는 main에서 무시한다. */
bool write_all(int fd, const std::string& data) {
    std::size_t sent = 0;
    while (sent < data.size()) {
        const ssize_t n = send(fd, data.data() + sent, data.size() - sent, 0);
        if (n > 0) sent += static_cast<std::size_t>(n);
        else if (n < 0 && errno == EINTR) continue;
        else return false;
    }
    return true;
}

/* 동시 송신을 직렬화한다. 목록 mutex를 잡은 채 네트워크 I/O를 하지 않는다. */
bool send_line(const std::shared_ptr<ClientInfo>& client, const std::string& line) {
    std::lock_guard<std::mutex> lock(client->send_mutex);
    if (!client->active) return false;
    return write_all(client->socket, line + "\n");
}

std::vector<std::shared_ptr<ClientInfo>> registered_snapshot() {
    std::lock_guard<std::mutex> lock(clients_mutex);
    std::vector<std::shared_ptr<ClientInfo>> result;
    for (const auto& c : clients) if (!c->nickname.empty()) result.push_back(c);
    return result;
}

void broadcast(const std::string& line) {
    const auto targets = registered_snapshot(); // 임계 구역을 복사까지만 최소화한다.
    for (const auto& c : targets) send_line(c, line);
}

std::string time_text(std::time_t value, const char* format) {
    char buffer[64];
    std::tm tm_value{};
    localtime_r(&value, &tm_value);
    std::strftime(buffer, sizeof(buffer), format, &tm_value);
    return buffer;
}

std::string clock_text() { return time_text(std::time(nullptr), "%H:%M:%S"); }

/* 닉네임 검사와 등록을 하나의 임계 구역에서 수행해 동시 중복 등록을 막는다. */
std::string register_nickname(const std::shared_ptr<ClientInfo>& client,
                              const std::string& raw) {
    const std::string nick = trim(raw);
    if (nick.empty()) return "닉네임은 비어 있을 수 없습니다.";
    if (nick.find_first_of(" \t") != std::string::npos)
        return "닉네임에는 공백을 사용할 수 없습니다.";
    if (utf8_length(nick) > MAX_NICK_CHARS)
        return "닉네임은 20자 이하여야 합니다.";
    std::lock_guard<std::mutex> lock(clients_mutex);
    for (const auto& c : clients)
        if (c != client && c->nickname == nick) return "이미 사용 중인 닉네임입니다.";
    client->nickname = nick;
    return "";
}

void send_users(const std::shared_ptr<ClientInfo>& client) {
    std::vector<std::string> names;
    {
        std::lock_guard<std::mutex> lock(clients_mutex);
        for (const auto& c : clients) if (!c->nickname.empty()) names.push_back(c->nickname);
    }
    std::string joined;
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (i) joined += ", ";
        joined += names[i];
    }
    send_line(client, "USERS " + std::to_string(names.size()) + " " + joined);
}

/* 귓속말 대상은 clients_mutex 아래에서 찾고 shared_ptr만 복사한 뒤 실제 송신한다. */
void whisper(const std::shared_ptr<ClientInfo>& sender, const std::string& body) {
    const auto split = body.find(' ');
    if (split == std::string::npos || trim(body.substr(split + 1)).empty()) {
        send_line(sender, "ERROR 사용법: /w [닉네임] [메시지]");
        return;
    }
    const std::string target_name = body.substr(0, split);
    const std::string message = trim(body.substr(split + 1));
    std::shared_ptr<ClientInfo> target;
    {
        std::lock_guard<std::mutex> lock(clients_mutex);
        for (const auto& c : clients) if (c->nickname == target_name) { target = c; break; }
    }
    if (!target) { send_line(sender, "ERROR 존재하지 않는 사용자입니다."); return; }
    const std::string line = "WHISPER " + clock_text() + " " + sender->nickname + " " +
                             target_name + " " + message;
    send_line(target, line);
    if (target != sender) send_line(sender, line);
}

void send_connection_time(const std::shared_ptr<ClientInfo>& client) {
    const std::time_t now = std::time(nullptr);
    long seconds = static_cast<long>(std::difftime(now, client->connected_at));
    const long hours = seconds / 3600; seconds %= 3600;
    const long minutes = seconds / 60; seconds %= 60;
    std::string duration;
    if (hours) duration += std::to_string(hours) + "시간 ";
    duration += std::to_string(minutes) + "분 " + std::to_string(seconds) + "초";
    send_line(client, "TIME " + time_text(client->connected_at, "%Y-%m-%d %H:%M:%S") + "|" + duration);
}

void process_line(const std::shared_ptr<ClientInfo>& client, const std::string& line,
                  bool& should_quit) {
    if (client->nickname.empty()) {
        if (line.rfind("NICK ", 0) != 0) { send_line(client, "NICK_ERROR 닉네임을 먼저 등록하세요."); return; }
        const std::string error = register_nickname(client, line.substr(5));
        if (!error.empty()) send_line(client, "NICK_ERROR " + error);
        else {
            send_line(client, "NICK_OK " + client->nickname);
            broadcast("SYSTEM " + client->nickname + "님이 입장했습니다.");
        }
        return;
    }
    if (line.rfind("MSG ", 0) == 0) {
        const std::string message = trim(line.substr(4));
        if (message.empty()) return;
        if (message.size() > MAX_MESSAGE) { send_line(client, "ERROR 메시지는 1000바이트 이하여야 합니다."); return; }
        broadcast("CHAT " + clock_text() + " " + client->nickname + " " + message);
    } else if (line.rfind("WHISPER ", 0) == 0) whisper(client, line.substr(8));
    else if (line == "USERS") send_users(client);
    else if (line == "TIME") send_connection_time(client);
    else if (line == "QUIT") should_quit = true;
    else send_line(client, "ERROR 알 수 없는 요청입니다.");
}

/*
 * 클라이언트별 pthread 진입점. TCP에는 메시지 경계가 없으므로 연결마다
 * 누적 버퍼를 두고 '\n'이 완성된 줄만 처리한다. 정상 QUIT, EOF, read 오류는
 * 모두 같은 정리 경로를 사용하여 다른 클라이언트 스레드에 영향을 주지 않는다.
 */
void* handle_client(void* arg) {
    std::unique_ptr<std::shared_ptr<ClientInfo>> holder(
        static_cast<std::shared_ptr<ClientInfo>*>(arg));
    const auto client = *holder;
    std::string pending;
    char buffer[1024];
    bool quit = false;
    while (!quit) {
        const ssize_t n = read(client->socket, buffer, sizeof(buffer));
        if (n > 0) {
            pending.append(buffer, static_cast<std::size_t>(n));
            if (pending.size() > MAX_LINE * 2) { send_line(client, "ERROR 수신 데이터가 너무 깁니다."); break; }
            std::size_t pos;
            while (!quit && (pos = pending.find('\n')) != std::string::npos) {
                std::string line = pending.substr(0, pos);
                pending.erase(0, pos + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.size() > MAX_LINE) { send_line(client, "ERROR 한 줄이 너무 깁니다."); quit = true; break; }
                process_line(client, line, quit);
            }
        } else if (n == 0) break;
        else if (errno != EINTR) break;
    }

    const std::string departed = client->nickname;
    {
        std::lock_guard<std::mutex> list_lock(clients_mutex);
        clients.erase(std::remove(clients.begin(), clients.end(), client), clients.end());
    }
    {
        std::lock_guard<std::mutex> send_lock(client->send_mutex);
        client->active = false;
        shutdown(client->socket, SHUT_RDWR);
        close(client->socket);
    }
    if (!departed.empty()) broadcast("SYSTEM " + departed + "님이 퇴장했습니다.");
    return nullptr;
}

bool parse_port(const char* text, uint16_t& port) {
    char* end = nullptr;
    errno = 0;
    const long value = std::strtol(text, &end, 10);
    if (errno || !end || *end != '\0' || value < 1 || value > 65535) return false;
    port = static_cast<uint16_t>(value);
    return true;
}
} // namespace

int main(int argc, char* argv[]) {
    if (argc != 2) { std::cerr << "사용법: " << argv[0] << " <port>\n"; return 1; }
    uint16_t port;
    if (!parse_port(argv[1], port)) { std::cerr << "유효한 포트(1~65535)를 입력하세요.\n"; return 1; }
    std::signal(SIGPIPE, SIG_IGN);

    const int server_socket = socket(AF_INET, SOCK_STREAM, 0);
    if (server_socket < 0) { perror("socket"); return 1; }
    int reuse = 1;
    setsockopt(server_socket, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(port); // 포트는 16비트이므로 htons를 사용한다.
    if (bind(server_socket, reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0 ||
        listen(server_socket, static_cast<int>(MAX_CLIENTS)) < 0) {
        perror("bind/listen"); close(server_socket); return 1;
    }
    std::cout << "채팅 서버가 " << port << " 포트에서 대기 중입니다.\n";

    while (true) {
        sockaddr_in peer{};
        socklen_t peer_size = sizeof(peer);
        const int fd = accept(server_socket, reinterpret_cast<sockaddr*>(&peer), &peer_size);
        if (fd < 0) { if (errno == EINTR) continue; perror("accept"); continue; }
        std::shared_ptr<ClientInfo> client;
        {
            std::lock_guard<std::mutex> lock(clients_mutex);
            if (clients.size() < MAX_CLIENTS) {
                client = std::make_shared<ClientInfo>(fd);
                clients.push_back(client);
            }
        }
        if (!client) { write_all(fd, "ERROR 서버의 최대 접속자 수를 초과했습니다.\n"); close(fd); continue; }

        // 클라이언트마다 독립 pthread를 만들어 느린 한 연결이 다른 연결의 수신을 막지 않게 한다.
        auto* argument = new std::shared_ptr<ClientInfo>(client);
        pthread_t thread;
        const int rc = pthread_create(&thread, nullptr, handle_client, argument);
        if (rc != 0) {
            delete argument;
            std::lock_guard<std::mutex> lock(clients_mutex);
            clients.erase(std::remove(clients.begin(), clients.end(), client), clients.end());
            close(fd);
            std::cerr << "pthread_create 실패: " << rc << '\n';
        } else {
            // 종료된 스레드의 자원을 자동 회수한다. 각 연결 정리는 해당 스레드가 담당한다.
            pthread_detach(thread);
        }
    }
}
