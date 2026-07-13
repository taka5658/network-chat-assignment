#include <arpa/inet.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#define BUFSIZE 1024

/*
 * 채팅 클라이언트 설계 의도:
 *
 * 구현 내용:
 * - 실행 인자로 서버 IP와 포트를 받아 TCP 서버에 connect()로 접속한다.
 * - 사용자가 입력한 문자열을 서버로 보내는 송신 스레드를 만든다.
 * - 서버가 보내는 메시지를 화면에 출력하는 수신 스레드를 만든다.
 * - /quit을 입력하면 서버에 종료 의사를 전달하고 소켓을 닫는다.
 *
 * 설계 의도:
 * - 송신과 수신을 각각 다른 스레드가 맡도록 하여, 메시지를 입력하는 중에도 다른 사람의 메시지를 바로 볼 수 있게 했다.
 * - /quit 명령을 입력하면 사용자가 명확하게 채팅을 종료할 수 있다.
 * - 서버가 제공하는 /help, /list, /time, /admin 비밀번호, /nick 새닉네임, /notice 메시지, /w 닉네임 메시지 기능을 그대로 사용할 수 있도록 일반 입력을 서버로 전달한다.
 * - 클라이언트는 서버의 명령어를 해석하지 않고 그대로 전송한다. 명령 처리 책임을 서버에 모아 기능 확장이 쉽도록 했다.
 */

/* 두 스레드가 같은 소켓과 실행 상태를 공유하므로 전역 변수로 관리한다. */
int sock = -1;
volatile int running = 1;

void error_handling(const char *message)
{
    fputs(message, stderr);
    fputc('\n', stderr);
    exit(1);
}

void *send_msg(void *arg)
{
    int serv_sock = *(int *)arg;
    char msg[BUFSIZE] = {0};

    /*
     * 사용자의 키보드 입력을 계속 읽어 서버로 보낸다.
     * fgets()를 사용하면 공백이 포함된 문장도 한 줄 단위로 보낼 수 있다.
     */
    while (running && fgets(msg, sizeof(msg), stdin) != NULL) {
        write(serv_sock, msg, strlen(msg));

        /*
         * /quit은 사용자가 직접 종료를 선택했다는 뜻이다.
         * shutdown()으로 송신 방향을 닫아 수신 스레드도 종료 흐름으로 들어갈 수 있게 한다.
         */
        if (strncmp(msg, "/quit", 5) == 0) {
            running = 0;
            shutdown(serv_sock, SHUT_WR);
            break;
        }
    }

    return NULL;
}

void *recv_msg(void *arg)
{
    int serv_sock = *(int *)arg;
    char msg[BUFSIZE] = {0};
    int str_len = 0;

    /*
     * 서버에서 오는 메시지를 계속 읽어 화면에 출력한다.
     * 이 작업을 별도 스레드로 분리했기 때문에 사용자가 입력 중이어도 새 메시지를 놓치지 않는다.
     */
    while (running) {
        str_len = read(serv_sock, msg, sizeof(msg) - 1);

        /* read()가 0 이하를 반환하면 서버 종료 또는 연결 끊김으로 보고 클라이언트를 종료한다. */
        if (str_len <= 0) {
            running = 0;
            break;
        }

        msg[str_len] = '\0';
        fputs(msg, stdout);
        fflush(stdout);
    }

    return NULL;
}

int main(int argc, char *argv[])
{
    struct sockaddr_in serv_addr;
    pthread_t snd_thread;
    pthread_t rcv_thread;

    if (argc != 3) {
        printf("Usage : %s <IP> <port>\n", argv[0]);
        exit(1);
    }

    /* TCP 방식의 IPv4 클라이언트 소켓을 생성한다. */
    sock = socket(PF_INET, SOCK_STREAM, 0);
    if (sock == -1) {
        error_handling("socket() error");
    }

    memset(&serv_addr, 0, sizeof(serv_addr));
    serv_addr.sin_family = AF_INET;
    serv_addr.sin_addr.s_addr = inet_addr(argv[1]);
    serv_addr.sin_port = htons(atoi(argv[2]));

    /* 사용자가 입력한 IP와 포트의 서버에 접속한다. */
    if (connect(sock, (struct sockaddr *)&serv_addr, sizeof(serv_addr)) == -1) {
        error_handling("connect() error");
    }

    printf("서버에 연결되었습니다.\n");

    /*
     * 송신과 수신을 분리하는 부분이다.
     * 채팅 프로그램은 입력과 수신이 동시에 일어나야 자연스럽게 사용할 수 있으므로 두 스레드를 사용한다.
     */
    pthread_create(&snd_thread, NULL, send_msg, (void *)&sock);
    pthread_create(&rcv_thread, NULL, recv_msg, (void *)&sock);

    pthread_join(snd_thread, NULL);
    running = 0;
    shutdown(sock, SHUT_RDWR);
    pthread_join(rcv_thread, NULL);

    /* 두 스레드가 모두 끝난 뒤 소켓을 닫아 자원을 정리한다. */
    close(sock);
    printf("채팅을 종료했습니다.\n");

    return 0;
}
