#include "kernel/types.h"
#include "kernel/stat.h"
#include "kernel/fcntl.h"
#include "user/user.h"

int main(void) {
  int fd = open("log", O_CREATE | O_WRONLY | O_APPEND | O_TRUNC);
  if(fork() == 0) {
    for(int i = 0; i < 200; i++) write(fd, "CCCCCCCCCCCCCCC\n", 16);
    exit(0);
  }
  int fd2 = open("log", O_WRONLY | O_APPEND);   // separate open
  for(int i = 0; i < 200; i++) write(fd2, "PPPPPPPPPPPPPPP\n", 16);
  wait(0);
  struct stat st;
  fstat(fd, &st);
  printf("size = %d (expect %d)\n", (int)st.size, 2*200*16);
  exit(0);
}
