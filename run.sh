gcc -Wall -Wextra -g \
  -I/usr/local/include \
  peer.c -o peer \
  -L/usr/local/lib -ldatachannel -lpthread
