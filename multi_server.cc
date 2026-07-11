//표준헤더더(운체 상관없이 사용 가능)
#include <cstdlib>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
//리눅스 헤더면 내가 왜 
#include <unistd.h>
#include <sys/types.h>  //sys디렉토리 안에 있는거 해주어.
#include <arpa/inet.h>
#include <sys/socket.h>
#include <pthread.h>    //pthread <- 운체 듣다와봣녀, 프로세스/쓰레드, 

#define BUFSIXE 1024
#define MAX_CLIENT  64

int clnt_socks[MAX_CLIENT];
int clnt_id = 0;

void error_handling(const char* message) {
    fputs(message, stderr);
    fputc('\n',stderr);
    exit(-1); // pointer 커널,하드웨어랑 가깝드어, 메모리 - 현재 실ㅐㅇ하ㄴ고 있는 
}


void* handle_clnt(void* arg){

    int clnt_sock = *((int*)arg);
    int str_len = 0;
    char msg[BUFSIXE] = {0,};
    int idx;

    while( 0 != (str_len = read(clnt_sock, msg, sizeof(msg)))){
        int idy = 0;

        while(idy <= clnt_id){ //서버한테 메세지 보낸 놈 제외하고 다 메세지 보내줘억
            if(clnt_sock != clnt_socks[idy]){ //clnt_socks는 서버 접속한 모든 사람, clnt_sock은 나에게 메세지를 보낸사람
                write(clnt_socks[idy], msg, str_len); //메세지를 보내는거
            }
            idy++;
        }//나오면 방을 나갓으

    }
    for(idx=0; idx<clnt_id; idx++){
        if(clnt_sock == clnt_socks[idx]){
            while(idx++ < clnt_id - 1){
                clnt_socks[idx] = clnt_socks[idx +1]; // 지금 끊긴애 방 빼고 뒤에 있는애 땡겨 오라는 거임~
                break;
            }
        }
    } // 멀티 스레드 서버가 ㄹㅇ로 이렇게 생겨버렸다는거임~

    clnt_id--;
    close(clnt_sock);
    return NULL;
}


int main(int argc, char* argv[]){

    int serv_sock; //정수형, 소켓은 전화기를 하나 구비하는 느낌. 받아주는 놈 걸어주는 놈 둘 다 전화기 구비해야함
    int clnt_sock;
    pthread_t t_id;

    struct sockaddr_in serv_addr;
    struct sockaddr_in clnt_addr;
    unsigned int clnt_addr_size;

    if(2 != argc){
        printf("Usage : %s <port>\n", argv[0]);
        exit(1);
    }
    //SOCK_STEAM : TCP, SOCK_DGRAM : UDP
    serv_sock = socket(PF_INET, SOCK_STREAM, 0);

    if( -1 == serv_sock){
        error_handling("socket() error");
    }

    memset(&serv_addr, 0, sizeof(serv_addr));
    serv_addr.sin_family = AF_INET;
    serv_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    serv_addr.sin_port = htonl(atoi(argv[1]));

    if(bind(serv_sock, (struct sockaddr*)&serv_addr, sizeof(serv_addr))){
        error_handling("bind() error"); 
    }
    if(-1 == listen(serv_sock, 5)){
        error_handling("listen() error");
    }

    clnt_addr_size = sizeof(clnt_addr);

    while(1){
        clnt_sock = accept(serv_sock, (struct sockaddr *)&clnt_addr, &clnt_addr_size);

        if( -1 == clnt_sock){
            error_handling("accept() error");
        }

        clnt_socks[clnt_id++] = clnt_sock;

        pthread_create(&t_id, NULL, handle_clnt, (void *)clnt_sock);
    }


    return 0;
}