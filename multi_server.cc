#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <ctime>
#include <iostream>
#include <memory>
#include <mutex>
#include <random>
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

enum class Rarity { NONE, COMMON, RARE, LEGENDARY };

const std::vector<std::string> COMMON_TITLES = {
    "애지문에 도착한", "아침밥 거른", "충전기 까먹은", "계절 수업 듣는", "코파는",
    "과제 제출 1분 남은", "와이파이 찾아다니는", "카페인으로 버티는", "강의실 잘못 들어간",
    "교수님 눈 피하는", "깃 충돌 난", "세미콜론 빼먹은", "버스 놓친", "비밀번호 또 틀린",
    "노트북 배터리 3퍼인", "점심 메뉴 못 고른", "종강만 하고 싶은", "에러 메시지 외면한",
    "백업 안 한", "팀플 답장 기다리는"
};
const std::vector<std::string> RARE_TITLES = {
    "컴네 과제 안한", "계절 수업 2개 듣는", "삼전 5에 사서 7에 판",
    "걸어다니다가 입에 러그버그 들어간", "슝더슝 하자"
};
const std::vector<std::string> LEGENDARY_TITLES = {
    "계절 수업 2전공 듣는", "하이닉스 16에 사서 30에 판"
};

/*
 * 소켓, 닉네임, 접속 시각과 현재 칭호/희귀도를 한 객체에 보관하면 채팅을
 * 만들 때 사용자의 장착 상태를 일관되게 복사할 수 있다. 칭호는 접속 동안만
 * 유지하며 새 가챠 결과가 기존 필드를 교체한다. shared_ptr는 목록 복사 후
 * mutex를 놓아도 객체 수명을 보장하고, send_mutex는 같은 TCP 스트림에
 * 여러 스레드의 줄이 서로 섞이는 것을 막는다.
 */
struct ClientInfo {
    explicit ClientInfo(int fd) : socket(fd), connected_at(std::time(nullptr)) {}
    int socket;
    std::string nickname;
    std::string title;
    Rarity title_rarity = Rarity::NONE;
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

std::string rarity_text(Rarity rarity) {
    if (rarity == Rarity::COMMON) return "평범";
    if (rarity == Rarity::RARE) return "희귀";
    if (rarity == Rarity::LEGENDARY) return "전설";
    return "없음";
}

/*
 * 각 클라이언트 작업 스레드가 독립 난수 생성기를 사용하므로 전역 엔진을
 * 동시에 수정하는 data race가 없다. 1~100 중 85까지 평범, 98까지 희귀,
 * 나머지 2개를 전설로 정한 뒤 해당 목록에서는 균등하게 하나를 뽑는다.
 */
void perform_gacha(const std::shared_ptr<ClientInfo>& client) {
    thread_local std::mt19937 generator(std::random_device{}());
    std::uniform_int_distribution<int> rarity_roll(1, 100);
    const int roll = rarity_roll(generator);
    Rarity rarity = Rarity::COMMON;
    const std::vector<std::string>* titles = &COMMON_TITLES;
    if (roll > 98) {
        rarity = Rarity::LEGENDARY;
        titles = &LEGENDARY_TITLES;
    } else if (roll > 85) {
        rarity = Rarity::RARE;
        titles = &RARE_TITLES;
    }
    std::uniform_int_distribution<std::size_t> title_roll(0, titles->size() - 1);
    const std::string title = (*titles)[title_roll(generator)];
    std::string nickname;
    {
        // 새 결과를 두 필드에 함께 기록하여 이전 장착 칭호를 락을 이용해서 atomic하게 교체한다.
        std::lock_guard<std::mutex> lock(clients_mutex);
        client->title_rarity = rarity;
        client->title = title;
        nickname = client->nickname;
    }
    const std::string rarity_name = rarity_text(rarity);
    send_line(client, "GACHA_RESULT\t" + rarity_name + "\t" + title);
    // 흔한 결과는 개인에게만 알리고, 희귀/전설만 전체 성취 알림으로 강조한다.
    if (rarity == Rarity::RARE || rarity == Rarity::LEGENDARY)
        broadcast("GACHA_NOTICE\t" + rarity_name + "\t" + nickname + "\t" + title);
}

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
        std::string nickname, title;
        Rarity rarity;
        {
            std::lock_guard<std::mutex> lock(clients_mutex);
            nickname = client->nickname;
            title = client->title;
            rarity = client->title_rarity;
        }
        // 공백을 포함하는 칭호를 안전하게 구분하기 위해 CHAT의 여섯 필드는 탭으로 나눈다.
        broadcast("CHAT\t" + clock_text() + "\t" + rarity_text(rarity) + "\t" +
                  title + "\t" + nickname + "\t" + message);
    } else if (line.rfind("WHISPER ", 0) == 0) whisper(client, line.substr(8));
    else if (line == "USERS") send_users(client);
    else if (line == "TIME") send_connection_time(client);
    else if (line == "GACHA") perform_gacha(client);
    else if (line == "QUIT") should_quit = true;
    else send_line(client, "ERROR 알 수 없는 요청입니다.");
}

/*
 * 클라이언트별 pthread 진입점. TCP에는 메시지 경계가 없으므로 연결마다 누적 버퍼를 두고 '\n'이 완성된 줄만 처리한다. 
 *정상 QUIT, EOF, read 오류는 모두 같은 정리 경로를 사용하여 다른 클라이언트 스레드에 영향을 주지 않는다.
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
