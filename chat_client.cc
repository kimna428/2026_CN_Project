#include <arpa/inet.h>
#include <atomic>
#include <algorithm>
#include <cerrno>
#include <csignal>
#include <iostream>
#include <mutex>
#include <poll.h>
#include <string>
#include <vector>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {
constexpr std::size_t MAX_MESSAGE = 1000;
std::atomic<bool> running{true};
std::mutex output_mutex;
constexpr const char* COLOR_RESET = "\033[0m";
constexpr const char* COLOR_BLUE = "\033[34m";
constexpr const char* COLOR_RED = "\033[31m";

struct ReceiverArgs {
    int fd;
    std::string pending; // 닉네임 승인 read가 미리 받아 둔 후속 프레임도 넘긴다.
};

bool write_all(int fd, const std::string& text) {
    std::size_t sent = 0;
    while (sent < text.size()) {
        const ssize_t n = send(fd, text.data() + sent, text.size() - sent, 0);
        if (n > 0) sent += static_cast<std::size_t>(n);
        else if (n < 0 && errno == EINTR) continue;
        else return false;
    }
    return true;
}
bool send_line(int fd, const std::string& line) { return write_all(fd, line + "\n"); }

std::string trim(const std::string& s) {
    const auto first = s.find_first_not_of(" \t\r");
    if (first == std::string::npos) return "";
    return s.substr(first, s.find_last_not_of(" \t\r") - first + 1);
}

std::vector<std::string> split_tabs(const std::string& line) {
    std::vector<std::string> fields;
    std::size_t start = 0;
    while (true) {
        const auto pos = line.find('\t', start);
        if (pos == std::string::npos) { fields.push_back(line.substr(start)); break; }
        fields.push_back(line.substr(start, pos - start));
        start = pos + 1;
    }
    return fields;
}

const char* rarity_color(const std::string& rarity) {
    if (rarity == "희귀") return COLOR_BLUE;
    if (rarity == "전설") return COLOR_RED;
    return "";
}

/*
 * 서버는 ANSI 코드를 보내지 않고 희귀도와 칭호 데이터만 보낸다. 따라서
 * 터미널 표현은 클라이언트가 담당하며, 색상 뒤에는 항상 RESET을 출력해
 * 닉네임이나 다음 메시지까지 색이 번지는 것을 방지한다.
 */
void print_protocol_line(const std::string& line) {
    std::lock_guard<std::mutex> lock(output_mutex);
    if (line.rfind("SYSTEM ", 0) == 0) std::cout << "[알림] " << line.substr(7) << '\n';
    else if (line.rfind("CHAT\t", 0) == 0) {
        const auto fields = split_tabs(line);
        if (fields.size() == 6) {
            std::cout << '[' << fields[1] << "] ";
            if (!fields[3].empty()) {
                const char* color = rarity_color(fields[2]);
                if (*color) std::cout << color;
                std::cout << '[' << fields[3] << ']';
                if (*color) std::cout << COLOR_RESET;
                std::cout << ' ';
            }
            std::cout << fields[4] << ": " << fields[5] << '\n';
        } else std::cout << "[오류] 잘못된 CHAT 응답을 무시했습니다.\n";
    } else if (line.rfind("GACHA_RESULT\t", 0) == 0) {
        const auto fields = split_tabs(line);
        if (fields.size() == 3) {
            const char* color = rarity_color(fields[1]);
            std::cout << "[가챠 결과] ";
            if (*color) std::cout << color;
            std::cout << '[' << fields[1] << "] [" << fields[2] << ']';
            if (*color) std::cout << COLOR_RESET;
            std::cout << '\n';
        } else std::cout << "[오류] 잘못된 GACHA_RESULT 응답을 무시했습니다.\n";
    } else if (line.rfind("GACHA_NOTICE\t", 0) == 0) {
        const auto fields = split_tabs(line);
        if (fields.size() == 4) {
            const char* color = rarity_color(fields[1]);
            if (*color) std::cout << color;
            std::cout << fields[2] << "님이 [" << fields[1] << "] [" << fields[3]
                      << "] 칭호를 얻으셨습니다.";
            if (*color) std::cout << COLOR_RESET;
            std::cout << '\n';
        } else std::cout << "[오류] 잘못된 GACHA_NOTICE 응답을 무시했습니다.\n";
    } else if (line.rfind("WHISPER ", 0) == 0) {
        const auto p1 = line.find(' ', 8), p2 = line.find(' ', p1 + 1), p3 = line.find(' ', p2 + 1);
        if (p1 != std::string::npos && p2 != std::string::npos && p3 != std::string::npos)
            std::cout << "[귓속말][" << line.substr(8, p1 - 8) << "] "
                << line.substr(p1 + 1, p2 - p1 - 1) << " → "
                << line.substr(p2 + 1, p3 - p2 - 1) << ": " << line.substr(p3 + 1) << '\n';
    } else if (line.rfind("USERS ", 0) == 0) {
        const auto split = line.find(' ', 6);
        if (split != std::string::npos) std::cout << "현재 접속자 " << line.substr(6, split - 6)
            << "명: " << line.substr(split + 1) << '\n';
    } else if (line.rfind("TIME ", 0) == 0) {
        const auto split = line.find('|', 5);
        if (split != std::string::npos) std::cout << "접속 시각: " << line.substr(5, split - 5)
            << "\n현재 접속 시간: " << line.substr(split + 1) << '\n';
    } else if (line.rfind("ERROR ", 0) == 0) std::cout << "[오류] " << line.substr(6) << '\n';
    std::cout.flush();
}

/* read 결과를 누적해 여러 줄/분할된 한 줄을 모두 올바르게 복원한다. */
bool read_line(int fd, std::string& pending, std::string& line) {
    char buffer[1024];
    while (true) {
        const auto pos = pending.find('\n');
        if (pos != std::string::npos) {
            line = pending.substr(0, pos); pending.erase(0, pos + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            return true;
        }
        const ssize_t n = read(fd, buffer, sizeof(buffer));
        if (n > 0) pending.append(buffer, static_cast<std::size_t>(n));
        else if (n < 0 && errno == EINTR) continue;
        else return false;
    }
}

/* 수신 전용 pthread 덕분에 사용자가 입력 중이어도 서버 알림을 즉시 출력한다. */
void* receive_messages(void* arg) {
    auto* args = static_cast<ReceiverArgs*>(arg);
    const int fd = args->fd;
    std::string pending = std::move(args->pending);
    std::string line;
    while (running && read_line(fd, pending, line)) print_protocol_line(line);
    if (running.exchange(false)) {
        std::lock_guard<std::mutex> lock(output_mutex);
        std::cout << "서버와의 연결이 끊겼습니다.\n" << std::flush;
    }
    shutdown(fd, SHUT_RDWR); // main의 주기적 stdin poll과 함께 종료를 전달한다.
    return nullptr;
}

bool parse_port(const char* text, uint16_t& port) {
    char* end = nullptr; errno = 0;
    const long n = std::strtol(text, &end, 10);
    if (errno || !end || *end || n < 1 || n > 65535) return false;
    port = static_cast<uint16_t>(n); return true;
}

void show_help() {
    std::lock_guard<std::mutex> lock(output_mutex);
    std::cout << "/help                    명령어 안내\n"
              << "/users                   현재 접속자 목록\n"
              << "/w [닉네임] [메시지]     귓속말\n"
              << "/time                    접속 시각과 접속 시간\n"
              << "/gacha                   랜덤 칭호 뽑기\n"
              << "/quit                    채팅 종료\n";
}

/*
 * std::getline이 파이프 입력을 내부에 미리 버퍼링하면 poll과 함께 쓸 때 다음
 * 줄을 놓칠 수 있다. stdin도 직접 누적해 터미널/파이프 모두 줄 단위로 읽고,
 * 300ms마다 running을 확인해 서버 종료 시 입력 대기를 끝낸다.
 */
bool read_input_line(std::string& pending, std::string& line) {
    while (running) {
        const auto pos = pending.find('\n');
        if (pos != std::string::npos) {
            line = pending.substr(0, pos); pending.erase(0, pos + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            return true;
        }
        pollfd stdin_poll{STDIN_FILENO, POLLIN, 0};
        const int ready = poll(&stdin_poll, 1, 300);
        if (ready < 0) { if (errno == EINTR) continue; return false; }
        if (ready == 0) continue;
        if (!(stdin_poll.revents & (POLLIN | POLLHUP))) return false;
        char buffer[512];
        const ssize_t n = read(STDIN_FILENO, buffer, sizeof(buffer));
        if (n > 0) pending.append(buffer, static_cast<std::size_t>(n));
        else return false;
    }
    return false;
}
} // namespace

int main(int argc, char* argv[]) {
    if (argc != 3) { std::cerr << "사용법: " << argv[0] << " <server-ip> <port>\n"; return 1; }
    uint16_t port;
    if (!parse_port(argv[2], port)) { std::cerr << "유효한 포트를 입력하세요.\n"; return 1; }
    std::signal(SIGPIPE, SIG_IGN);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { perror("socket"); return 1; }
    sockaddr_in server{}; server.sin_family = AF_INET; server.sin_port = htons(port);
    if (inet_pton(AF_INET, argv[1], &server.sin_addr) != 1) {
        std::cerr << "올바른 IPv4 주소를 입력하세요.\n"; close(fd); return 1;
    }
    if (connect(fd, reinterpret_cast<sockaddr*>(&server), sizeof(server)) < 0) {
        perror("서버 연결 실패"); close(fd); return 1;
    }
    std::cout << "=================================\n        Terminal Chat\n=================================\n"
              << "서버에 연결되었습니다.\n";

    // 닉네임 승인까지는 동기적으로 주고받아 중복 시 같은 프로그램에서 재입력한다.
    std::string pending, response, nickname, input_pending;
    while (true) {
        std::cout << "닉네임을 입력하세요: " << std::flush;
        if (!read_input_line(input_pending, nickname)) { close(fd); return 0; }
        if (!send_line(fd, "NICK " + nickname) || !read_line(fd, pending, response)) {
            std::cerr << "닉네임 등록 중 서버 연결이 끊겼습니다.\n"; close(fd); return 1;
        }
        if (response.rfind("NICK_OK ", 0) == 0) { nickname = response.substr(8); break; }
        if (response.rfind("NICK_ERROR ", 0) == 0) std::cout << "[오류] " << response.substr(11) << '\n';
        else print_protocol_line(response);
    }
    std::cout << nickname << "님, 환영합니다.\n명령어를 확인하려면 /help를 입력하세요.\n";

    pthread_t receiver;
    ReceiverArgs receiver_args{fd, std::move(pending)};
    if (pthread_create(&receiver, nullptr, receive_messages, &receiver_args) != 0) {
        std::cerr << "수신 스레드를 만들 수 없습니다.\n"; close(fd); return 1;
    }
    std::string input;
    while (running) {
        if (!read_input_line(input_pending, input)) { send_line(fd, "QUIT"); break; }
        // 탭 기반 응답 프로토콜의 필드 수가 깨지지 않도록 사용자 탭은 공백으로 바꾼다.
        std::replace(input.begin(), input.end(), '\t', ' ');
        const std::string cleaned = trim(input);
        if (cleaned.empty()) continue;
        std::string protocol;
        if (cleaned == "/quit") { send_line(fd, "QUIT"); break; }
        else if (cleaned == "/help") { show_help(); continue; }
        else if (cleaned == "/users") protocol = "USERS";
        else if (cleaned == "/time") protocol = "TIME";
        else if (cleaned == "/gacha") protocol = "GACHA";
        else if (cleaned.rfind("/w", 0) == 0) {
            if (cleaned.size() < 4 || cleaned[2] != ' ') {
                std::cout << "사용법: /w [닉네임] [메시지]\n"; continue;
            }
            protocol = "WHISPER " + cleaned.substr(3);
        } else if (cleaned[0] == '/') { std::cout << "알 수 없는 명령어입니다. /help를 확인하세요.\n"; continue; }
        else {
            if (cleaned.size() > MAX_MESSAGE) { std::cout << "메시지는 1000바이트 이하여야 합니다.\n"; continue; }
            protocol = "MSG " + cleaned;
        }
        if (!send_line(fd, protocol)) { std::cout << "메시지 전송에 실패했습니다.\n"; break; }
    }
    running = false;
    shutdown(fd, SHUT_RDWR);
    pthread_join(receiver, nullptr); // 수신 스레드 자원을 회수한 뒤 소켓을 한 곳에서 닫는다.
    close(fd);
    return 0;
}
