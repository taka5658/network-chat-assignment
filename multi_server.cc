#include <arpa/inet.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <string>
#include <vector>

#define BUFSIZE 1024
#define MAX_CLIENT 64
#define NAME_SIZE 32
#define ADMIN_PASSWORD "admin1234"

/*
 * AI를 활용한 채팅 프로그램 설계와 구현
 *
 * 구현 내용:
 * - TCP 서버 소켓을 열고 여러 클라이언트의 접속을 accept()로 받는다.
 * - 클라이언트가 접속할 때마다 pthread_create()로 전용 처리 스레드를 만든다.
 * - 각 클라이언트는 처음 접속 시 닉네임을 등록하고, 이후 채팅 메시지나 명령어를 보낸다.
 * - 일반 메시지는 "[닉네임] 메시지" 형태로 다른 모든 사용자에게 전달한다.
 * - 추가 기능으로 입장/퇴장 알림, 사용법 확인(/help), 접속자 목록(/list), 귓속말(/w 닉네임 메시지),
 *   접속 시간(/time), 관리자 인증(/admin 비밀번호), 관리자 전용 공지(/notice 메시지),
 *   닉네임 변경(/nick 새닉네임), 이모티콘 변환, 잘못된 명령어 안내, 종료(/quit)를 구현했다.
 *
 * 설계 의도:
 * - 기존 서버의 핵심 조건인 "클라이언트마다 스레드 하나를 배정하는 multi thread 방식"을 유지했다.
 * - 사용자가 실제 채팅 프로그램처럼 느낄 수 있도록 닉네임, 입장/퇴장 알림, 귓속말, 접속자 목록,
 *   접속 시간 표시, 관리자 권한, 공지, 닉네임 변경, 이모티콘 기능을 추가했다.
 * - 여러 스레드가 동시에 클라이언트 목록을 읽고 수정하므로 mutex로 공유 데이터를 보호한다.
 * - TCP는 데이터가 메시지 단위가 아니라 바이트 흐름으로 전달되므로, 서버에서 줄바꿈('\n') 기준으로 메시지를 나누어 처리한다.
 */

/*
 * 한 명의 접속자를 표현하는 구조체이다.
 * 소켓 번호만 저장하면 사용자를 구분하기 어렵기 때문에 닉네임과 접속 시각도 함께 저장했다.
 */
struct ClientInfo {
    int sock;
    char nickname[NAME_SIZE];
    time_t connected_at;
    bool is_admin;
};

/*
 * clients는 모든 접속자가 공유하는 전역 목록이다.
 * 여러 클라이언트 스레드가 동시에 접근할 수 있으므로 clients_mutex로 보호한다.
 */
std::vector<ClientInfo> clients;
pthread_mutex_t clients_mutex = PTHREAD_MUTEX_INITIALIZER;

void error_handling(const char *message)
{
    fputs(message, stderr);
    fputc('\n', stderr);
    exit(1);
}

void trim_newline(char *str)
{
    size_t len = strlen(str);

    while (len > 0 && (str[len - 1] == '\n' || str[len - 1] == '\r')) {
        str[len - 1] = '\0';
        len--;
    }
}

/*
 * time_t 값을 사람이 읽기 쉬운 "YYYY-MM-DD HH:MM:SS" 형식으로 변환한다.
 * 접속 시간을 숫자 그대로 보여주면 사용자가 이해하기 어렵기 때문에 화면 표시용 문자열로 바꾼다.
 */
std::string format_time(time_t value)
{
    char time_buf[64] = {0};
    struct tm time_info;

    localtime_r(&value, &time_info);
    strftime(time_buf, sizeof(time_buf), "%Y-%m-%d %H:%M:%S", &time_info);

    return std::string(time_buf);
}

/* write() 호출을 한 곳으로 모아 서버 메시지 전송 코드를 단순하게 유지한다. */
void send_to_sock(int sock, const std::string &msg)
{
    write(sock, msg.c_str(), msg.size());
}

/*
 * 채팅에서 자주 쓰는 간단한 이모티콘 단축어를 텍스트 표현으로 바꾼다.
 * 터미널 환경에서는 그림 이모지가 깨질 수 있으므로 ASCII 입력을 한글 표현으로 변환했다.
 */
void replace_all(std::string &text, const std::string &from, const std::string &to)
{
    size_t pos = 0;

    while ((pos = text.find(from, pos)) != std::string::npos) {
        text.replace(pos, from.size(), to);
        pos += to.size();
    }
}

std::string apply_emoticons(std::string text)
{
    replace_all(text, ":)", "[웃음]");
    replace_all(text, ":(", "[슬픔]");
    replace_all(text, "<3", "[하트]");
    replace_all(text, ":thumb:", "[최고]");
    replace_all(text, ":ok:", "[좋아요]");

    return text;
}

/*
 * 닉네임 입력 단계에서 한 줄을 안전하게 읽기 위한 함수이다.
 * read()는 한 번에 정확히 한 줄만 온다는 보장이 없으므로 '\n'이 나올 때까지 모아 처리한다.
 */
bool read_line_from_sock(int sock, std::string &line)
{
    char ch = '\0';
    line.clear();

    while (read(sock, &ch, 1) > 0) {
        if (ch == '\n') {
            break;
        }

        if (ch != '\r' && line.size() < BUFSIZE - 1) {
            line += ch;
        }
    }

    return !line.empty() || ch == '\n';
}

/*
 * 닉네임 규칙 검사 함수이다.
 * 귓속말(/w 닉네임 메시지)과 닉네임 변경(/nick 새닉네임)은 공백으로 명령어를 구분하므로
 * 닉네임 안에 공백을 허용하면 서버가 대상을 정확히 찾기 어렵다.
 */
bool is_valid_nickname(const std::string &nickname)
{
    if (nickname.empty() || nickname.size() >= NAME_SIZE) {
        return false;
    }

    if (nickname.find_first_of(" \t\r\n") != std::string::npos) {
        return false;
    }

    return true;
}

void send_nickname_rule(int clnt_sock)
{
    send_to_sock(clnt_sock, "[서버] 닉네임은 공백 없이 31자 이내로 입력해주세요.\n");
}

/*
 * /help 명령과 입장 안내에서 함께 사용하는 도움말 메시지이다.
 * 안내 내용을 한 함수로 모아두면 명령어가 추가되어도 한 곳만 수정하면 된다.
 */
std::string make_help_message(bool is_admin)
{
    std::string help =
        "[서버] 사용 가능한 명령어\n"
        "  /help              (사용법 확인)\n"
        "  /list              (접속자 목록)\n"
        "  /time              (접속 시간)\n"
        "  /nick 새닉네임     (닉네임 변경, 공백 없이 31자 이내)\n"
        "  /w 닉네임 메시지   (귓속말)\n";

    if (is_admin) {
        help += "  /notice 메시지     (공지)\n";
    }

    help +=
        "  /quit              (종료)\n"
        "[서버] 이모티콘 사용법\n"
        "  :)       -> [웃음]\n"
        "  :(       -> [슬픔]\n"
        "  <3       -> [하트]\n"
        "  :thumb:  -> [최고]\n"
        "  :ok:     -> [좋아요]\n";

    return help;
}

bool is_admin_client(int clnt_sock);

void send_help_message(int clnt_sock)
{
    send_to_sock(clnt_sock, make_help_message(is_admin_client(clnt_sock)));
}

/* 퇴장 처리처럼 소켓 번호를 기준으로 사용자를 찾아야 할 때 사용한다. */
int find_client_index_by_sock(int sock)
{
    for (size_t i = 0; i < clients.size(); i++) {
        if (clients[i].sock == sock) {
            return (int)i;
        }
    }

    return -1;
}

/* 귓속말처럼 닉네임을 기준으로 상대방을 찾아야 할 때 사용한다. */
int find_client_index_by_name(const char *nickname)
{
    for (size_t i = 0; i < clients.size(); i++) {
        if (strcmp(clients[i].nickname, nickname) == 0) {
            return (int)i;
        }
    }

    return -1;
}

/*
 * 전체 채팅 전송 함수이다.
 * 메시지를 보낸 사람에게 같은 메시지가 다시 돌아가면 화면이 중복되어 보이므로 except_sock은 제외한다.
 */
void broadcast_message(const std::string &msg, int except_sock)
{
    pthread_mutex_lock(&clients_mutex);

    for (size_t i = 0; i < clients.size(); i++) {
        if (clients[i].sock != except_sock) {
            send_to_sock(clients[i].sock, msg);
        }
    }

    pthread_mutex_unlock(&clients_mutex);
}

/*
 * /list 명령 처리 함수이다.
 * 사용자는 현재 방에 누가 있는지 알아야 귓속말 대상을 고를 수 있으므로 접속자 목록 기능을 추가했다.
 * 요청한 사용자의 닉네임 옆에는 " (나)"를 붙여 자신의 현재 닉네임을 쉽게 확인할 수 있게 했다.
 */
void send_user_list(int clnt_sock)
{
    std::string list_msg = "[서버] 현재 접속자: ";

    pthread_mutex_lock(&clients_mutex);

    if (clients.empty()) {
        list_msg += "없음";
    } else {
        for (size_t i = 0; i < clients.size(); i++) {
            if (i > 0) {
                list_msg += ", ";
            }
            list_msg += clients[i].nickname;
            if (clients[i].is_admin) {
                list_msg += " (관리자)";
            }
            if (clients[i].sock == clnt_sock) {
                list_msg += " (나)";
            }
        }
    }

    pthread_mutex_unlock(&clients_mutex);

    list_msg += "\n";
    send_to_sock(clnt_sock, list_msg);
}

/*
 * /time 명령 처리 함수이다.
 * 본인이 언제 접속했는지와 얼마나 오래 접속 중인지 보여주어 사용자가 현재 세션 정보를 확인할 수 있게 했다.
 */
void send_connection_time(int clnt_sock)
{
    pthread_mutex_lock(&clients_mutex);

    int idx = find_client_index_by_sock(clnt_sock);
    if (idx == -1) {
        pthread_mutex_unlock(&clients_mutex);
        send_to_sock(clnt_sock, "[서버] 접속 시간 정보를 찾을 수 없습니다.\n");
        return;
    }

    time_t connected_at = clients[idx].connected_at;
    std::string nickname = clients[idx].nickname;
    time_t now = time(NULL);
    long elapsed = (long)difftime(now, connected_at);

    pthread_mutex_unlock(&clients_mutex);

    std::string time_msg = "[서버] ";
    time_msg += nickname;
    time_msg += "님의 접속 시간: ";
    time_msg += format_time(connected_at);
    time_msg += " (";
    time_msg += std::to_string(elapsed / 60);
    time_msg += "분 ";
    time_msg += std::to_string(elapsed % 60);
    time_msg += "초째 접속 중)\n";

    send_to_sock(clnt_sock, time_msg);
}

/*
 * 현재 소켓이 관리자 권한을 가지고 있는지 확인한다.
 * 일반 사용자와 관리자의 차이는 /notice 사용 가능 여부 하나로만 제한했다.
 */
bool is_admin_client(int clnt_sock)
{
    bool result = false;

    pthread_mutex_lock(&clients_mutex);

    int idx = find_client_index_by_sock(clnt_sock);
    if (idx != -1) {
        result = clients[idx].is_admin;
    }

    pthread_mutex_unlock(&clients_mutex);
    return result;
}

bool has_admin_client()
{
    bool result = false;

    pthread_mutex_lock(&clients_mutex);

    for (size_t i = 0; i < clients.size(); i++) {
        if (clients[i].is_admin) {
            result = true;
            break;
        }
    }

    pthread_mutex_unlock(&clients_mutex);
    return result;
}

/*
 * /admin 비밀번호 명령 처리 함수이다.
 * 닉네임이 아니라 비밀번호 인증으로 관리자 권한을 얻도록 하여, 특정 이름에 권한이 묶이지 않게 했다.
 */
void grant_admin_role(int clnt_sock, const char *nickname, const std::string &line)
{
    const size_t command_len = strlen("/admin ");
    std::string password;

    if (line.size() >= command_len) {
        password = line.substr(command_len);
    }

    if (password.empty()) {
        send_to_sock(clnt_sock, "[서버] 관리자 인증 형식: /admin 비밀번호\n");
        return;
    }

    if (password != ADMIN_PASSWORD) {
        send_to_sock(clnt_sock, "[서버] 관리자 비밀번호가 틀렸습니다.\n");
        return;
    }

    pthread_mutex_lock(&clients_mutex);

    int my_idx = find_client_index_by_sock(clnt_sock);
    if (my_idx == -1) {
        pthread_mutex_unlock(&clients_mutex);
        send_to_sock(clnt_sock, "[서버] 관리자 권한 부여 중 사용자 정보를 찾을 수 없습니다.\n");
        return;
    }

    if (clients[my_idx].is_admin) {
        pthread_mutex_unlock(&clients_mutex);
        send_to_sock(clnt_sock, "[서버] 이미 관리자입니다.\n");
        return;
    }

    for (size_t i = 0; i < clients.size(); i++) {
        if (clients[i].is_admin) {
            pthread_mutex_unlock(&clients_mutex);
            send_to_sock(clnt_sock, "[서버] 이미 다른 관리자가 있습니다.\n");
            return;
        }
    }

    clients[my_idx].is_admin = true;
    pthread_mutex_unlock(&clients_mutex);

    std::string admin_msg = "[서버] ";
    admin_msg += nickname;
    admin_msg += "님이 관리자가 되었습니다.\n";
    broadcast_message(admin_msg, -1);
}

/*
 * /notice 메시지 명령 처리 함수이다.
 * 중요한 내용을 일반 채팅과 구분해 전체 사용자에게 전달하기 위한 확장 기능이다.
 * 공지는 채팅방 전체에 영향을 주므로 /admin 비밀번호로 인증한 관리자만 사용할 수 있다.
 */
void send_notice_message(int clnt_sock, const std::string &line)
{
    const size_t command_len = strlen("/notice ");
    std::string notice_text;

    if (line.size() >= command_len) {
        notice_text = line.substr(command_len);
    }

    if (notice_text.empty()) {
        send_to_sock(clnt_sock, "[서버] 공지 형식: /notice 메시지\n");
        return;
    }

    if (!is_admin_client(clnt_sock)) {
        send_to_sock(clnt_sock, "[서버] 관리자가 아닙니다.\n");
        return;
    }

    notice_text = apply_emoticons(notice_text);

    std::string notice_msg = "[공지] ";
    notice_msg += notice_text;
    notice_msg += "\n";

    /* 공지는 작성자도 같은 형식으로 확인할 수 있도록 except_sock을 -1로 두어 모두에게 보낸다. */
    broadcast_message(notice_msg, -1);
}

/*
 * /nick 새닉네임 명령 처리 함수이다.
 * 사용자가 채팅 중에도 자신을 표현하는 이름을 바꿀 수 있게 하되,
 * 귓속말 대상이 모호해지지 않도록 중복 닉네임은 허용하지 않는다.
 */
void change_nickname(int clnt_sock, char *current_nickname, const std::string &line)
{
    const size_t command_len = strlen("/nick ");
    std::string new_name;

    if (line.size() >= command_len) {
        new_name = line.substr(command_len);
    }

    if (new_name.empty()) {
        send_to_sock(clnt_sock, "[서버] 닉네임 변경 형식: /nick 새닉네임\n");
        send_nickname_rule(clnt_sock);
        return;
    }

    if (!is_valid_nickname(new_name)) {
        send_nickname_rule(clnt_sock);
        return;
    }

    if (strcmp(current_nickname, new_name.c_str()) == 0) {
        send_to_sock(clnt_sock, "[서버] 현재 닉네임과 같습니다.\n");
        return;
    }

    std::string old_nickname = current_nickname;

    pthread_mutex_lock(&clients_mutex);

    int my_idx = find_client_index_by_sock(clnt_sock);
    if (my_idx == -1) {
        pthread_mutex_unlock(&clients_mutex);
        send_to_sock(clnt_sock, "[서버] 닉네임 변경 중 사용자 정보를 찾을 수 없습니다.\n");
        return;
    }

    if (find_client_index_by_name(new_name.c_str()) != -1) {
        pthread_mutex_unlock(&clients_mutex);
        send_to_sock(clnt_sock, "[서버] 이미 사용 중인 닉네임입니다.\n");
        return;
    }

    strncpy(clients[my_idx].nickname, new_name.c_str(), NAME_SIZE - 1);
    clients[my_idx].nickname[NAME_SIZE - 1] = '\0';
    strncpy(current_nickname, new_name.c_str(), NAME_SIZE - 1);
    current_nickname[NAME_SIZE - 1] = '\0';

    pthread_mutex_unlock(&clients_mutex);

    std::string change_msg = "[서버] ";
    change_msg += old_nickname;
    change_msg += "님이 닉네임을 ";
    change_msg += new_name;
    change_msg += "(으)로 변경했습니다.\n";

    /* 변경 사실은 모든 사용자가 알아야 이후 대화와 귓속말에서 혼동이 없다. */
    broadcast_message(change_msg, -1);
}

/*
 * /w 닉네임 메시지 명령 처리 함수이다.
 * 전체 채팅과 개인 대화를 구분해 사용자 선택권을 늘리는 확장 기능이다.
 */
void send_private_message(int clnt_sock, const char *sender, char *msg)
{
    char target[NAME_SIZE] = {0};
    char private_msg[BUFSIZE] = {0};

    /*
     * 귓속말 형식: /w 닉네임 메시지
     * 사용자가 명령을 외우기 쉽도록 메신저에서 흔히 쓰는 짧은 명령어를 사용했다.
     */
    if (sscanf(msg, "/w %31s %[^\n]", target, private_msg) < 2) {
        send_to_sock(clnt_sock, "[서버] 귓속말 형식: /w 닉네임 메시지\n");
        return;
    }

    pthread_mutex_lock(&clients_mutex);
    int target_idx = find_client_index_by_name(target);

    if (target_idx == -1) {
        pthread_mutex_unlock(&clients_mutex);
        send_to_sock(clnt_sock, "[서버] 해당 닉네임의 사용자가 없습니다.\n");
        return;
    }

    std::string formatted = "[귓속말] ";
    formatted += sender;
    formatted += ": ";
    formatted += apply_emoticons(private_msg);
    formatted += "\n";

    send_to_sock(clients[target_idx].sock, formatted);
    pthread_mutex_unlock(&clients_mutex);

    std::string confirm = "[서버] ";
    confirm += target;
    confirm += "님에게 귓속말을 보냈습니다.\n";
    send_to_sock(clnt_sock, confirm);
}

/*
 * 클라이언트 연결이 끊기면 전역 접속자 목록에서 제거한다.
 * 제거한 닉네임을 호출자에게 돌려주어 퇴장 알림 메시지에 사용할 수 있게 했다.
 */
void remove_client(int clnt_sock, char *nickname, bool *was_admin)
{
    pthread_mutex_lock(&clients_mutex);

    int idx = find_client_index_by_sock(clnt_sock);
    if (idx != -1) {
        strcpy(nickname, clients[idx].nickname);
        *was_admin = clients[idx].is_admin;
        clients.erase(clients.begin() + idx);
    }

    pthread_mutex_unlock(&clients_mutex);
}

/*
 * 클라이언트 하나를 담당하는 스레드 함수이다.
 * 이 함수가 여러 개 동시에 실행되기 때문에 서버는 여러 사용자의 채팅을 병렬로 처리할 수 있다.
 */
void *handle_clnt(void *arg)
{
    int clnt_sock = *(int *)arg;
    free(arg);

    char nickname[NAME_SIZE] = {0};
    char msg[BUFSIZE] = {0};
    int str_len = 0;
    int current_user_count = 0;
    std::string pending;

    /*
     * 접속 직후 닉네임을 먼저 받아 이후 메시지 표시와 귓속말 대상 검색에 사용한다.
     * 이미 사용 중인 닉네임이 입력되더라도 연결을 끊지 않고 다시 입력하게 하여 사용자 경험을 개선했다.
     */
    while (1) {
        std::string input_name;
        send_to_sock(clnt_sock, "[서버] 닉네임을 입력하세요: ");

        if (!read_line_from_sock(clnt_sock, input_name)) {
            close(clnt_sock);
            return NULL;
        }

        if (!is_valid_nickname(input_name)) {
            send_nickname_rule(clnt_sock);
            continue;
        }

        strncpy(nickname, input_name.c_str(), NAME_SIZE - 1);
        nickname[NAME_SIZE - 1] = '\0';

        pthread_mutex_lock(&clients_mutex);

        /* 최대 접속자 수를 제한하여 배열/메모리 관리가 예측 가능하도록 했다. */
        if ((int)clients.size() >= MAX_CLIENT) {
            pthread_mutex_unlock(&clients_mutex);
            send_to_sock(clnt_sock, "[서버] 접속 인원이 가득 찼습니다.\n");
            close(clnt_sock);
            return NULL;
        }

        /* 같은 닉네임이 있으면 귓속말 대상이 모호해지므로 중복 닉네임은 허용하지 않는다. */
        if (find_client_index_by_name(nickname) != -1) {
            pthread_mutex_unlock(&clients_mutex);
            send_to_sock(clnt_sock, "[서버] 이미 사용 중인 닉네임입니다. 다른 닉네임을 입력해주세요.\n");
            continue;
        }

        /* 검증이 끝난 사용자를 전역 접속자 목록에 등록한다. */
        ClientInfo new_client;
        new_client.sock = clnt_sock;
        strncpy(new_client.nickname, nickname, NAME_SIZE - 1);
        new_client.nickname[NAME_SIZE - 1] = '\0';
        new_client.connected_at = time(NULL);
        new_client.is_admin = false;
        clients.push_back(new_client);
        current_user_count = (int)clients.size();

        pthread_mutex_unlock(&clients_mutex);
        break;
    }

    std::string welcome = "[서버] 채팅방에 입장했습니다.\n";
    welcome += "[서버] 현재 접속자 수: ";
    welcome += std::to_string(current_user_count);
    welcome += "명 (나 포함)\n";
    welcome += "[서버] 메시지를 입력하면 전체 채팅으로 전송됩니다.\n";
    welcome += "[서버] /help를 입력하면 명령어와 이모티콘 사용법을 볼 수 있습니다.\n";
    send_to_sock(clnt_sock, welcome);

    /* 다른 사용자에게 새 사용자의 입장을 알려 채팅방 상태를 자연스럽게 공유한다. */
    std::string join_msg = "[서버] ";
    join_msg += nickname;
    join_msg += "님이 입장했습니다.\n";
    broadcast_message(join_msg, clnt_sock);

    while ((str_len = read(clnt_sock, msg, sizeof(msg) - 1)) > 0) {
        msg[str_len] = '\0';
        pending += msg;

        /*
         * TCP는 메시지 경계가 없는 스트림 방식이다.
         * 사용자가 여러 줄을 빠르게 보내면 read() 한 번에 여러 명령이 들어올 수 있으므로
         * 서버에서 '\n' 기준으로 직접 나누어 처리한다.
         */
        size_t newline_pos = 0;
        while ((newline_pos = pending.find('\n')) != std::string::npos) {
            std::string line = pending.substr(0, newline_pos);
            pending.erase(0, newline_pos + 1);

            if (!line.empty() && line[line.size() - 1] == '\r') {
                line.erase(line.size() - 1);
            }

            if (line.empty()) {
                continue;
            }

            /* 명령어와 일반 메시지를 구분하여 서버 기능을 확장했다. */
            if (line == "/quit") {
                goto disconnect_client;
            }

            if (line == "/help") {
                send_help_message(clnt_sock);
                continue;
            }

            if (line == "/list") {
                send_user_list(clnt_sock);
                continue;
            }

            if (line == "/time") {
                send_connection_time(clnt_sock);
                continue;
            }

            if (line == "/admin" || line.find("/admin ") == 0) {
                grant_admin_role(clnt_sock, nickname, line);
                continue;
            }

            if (line == "/nick" || line.find("/nick ") == 0) {
                change_nickname(clnt_sock, nickname, line);
                continue;
            }

            if (line == "/notice" || line.find("/notice ") == 0) {
                send_notice_message(clnt_sock, line);
                continue;
            }

            if (line.find("/w ") == 0) {
                char line_buf[BUFSIZE] = {0};
                strncpy(line_buf, line.c_str(), BUFSIZE - 1);
                send_private_message(clnt_sock, nickname, line_buf);
                continue;
            }

            /*
             * '/'로 시작하면 사용자가 명령어를 입력하려 한 것으로 본다.
             * 알 수 없는 명령어를 전체 채팅으로 보내면 다른 사용자에게 혼란을 줄 수 있으므로
             * 보낸 사람에게만 /help 안내를 보여준다.
             */
            if (line[0] == '/') {
                send_to_sock(clnt_sock, "[서버] 알 수 없는 명령어입니다. /help를 입력해 사용법을 확인하세요.\n");
                continue;
            }

            std::string chat_msg = "[";
            chat_msg += nickname;
            chat_msg += "] ";
            chat_msg += apply_emoticons(line);
            chat_msg += "\n";
            broadcast_message(chat_msg, clnt_sock);
        }
    }

disconnect_client:
    /* read() 실패, 연결 종료, /quit 모두 같은 퇴장 처리 흐름을 사용한다. */
    char removed_name[NAME_SIZE] = {0};
    bool removed_admin = false;
    remove_client(clnt_sock, removed_name, &removed_admin);

    if (strlen(removed_name) > 0) {
        std::string leave_msg = "[서버] ";
        leave_msg += removed_name;
        leave_msg += "님이 퇴장했습니다.\n";
        broadcast_message(leave_msg, clnt_sock);

        if (removed_admin) {
            broadcast_message("[서버] 관리자가 퇴장했습니다.\n", clnt_sock);
        }
    }

    close(clnt_sock);
    return NULL;
}

int main(int argc, char *argv[])
{
    int serv_sock;
    int clnt_sock;
    pthread_t t_id;

    struct sockaddr_in serv_addr;
    struct sockaddr_in clnt_addr;
    socklen_t clnt_addr_size;

    if (argc != 2) {
        printf("Usage : %s <port>\n", argv[0]);
        exit(1);
    }

    /* TCP 방식의 IPv4 서버 소켓을 생성한다. */
    serv_sock = socket(PF_INET, SOCK_STREAM, 0);
    if (serv_sock == -1) {
        error_handling("socket() error");
    }

    memset(&serv_addr, 0, sizeof(serv_addr));
    serv_addr.sin_family = AF_INET;
    serv_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    serv_addr.sin_port = htons(atoi(argv[1]));

    /* 사용자가 실행 인자로 지정한 포트를 서버 소켓에 연결한다. */
    if (bind(serv_sock, (struct sockaddr *)&serv_addr, sizeof(serv_addr)) == -1) {
        error_handling("bind() error");
    }

    /* 클라이언트 접속 요청을 받을 수 있도록 대기 상태로 전환한다. */
    if (listen(serv_sock, 5) == -1) {
        error_handling("listen() error");
    }

    printf("채팅 서버가 시작되었습니다. port=%s\n", argv[1]);

    clnt_addr_size = sizeof(clnt_addr);

    while (1) {
        /* 접속 요청이 들어오면 accept()가 새 클라이언트 전용 소켓을 반환한다. */
        clnt_sock = accept(serv_sock, (struct sockaddr *)&clnt_addr, &clnt_addr_size);
        if (clnt_sock == -1) {
            continue;
        }

        int *sock = (int *)malloc(sizeof(int));
        if (sock == NULL) {
            close(clnt_sock);
            continue;
        }

        *sock = clnt_sock;

        /*
         * 과제 조건인 multi thread 구조의 핵심 부분이다.
         * 각 클라이언트를 독립 스레드로 처리하여 한 사용자의 입력 대기가 다른 사용자에게 영향을 주지 않게 한다.
         */
        pthread_create(&t_id, NULL, handle_clnt, sock);
        pthread_detach(t_id);
    }

    close(serv_sock);
    return 0;
}
