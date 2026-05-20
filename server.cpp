// stdlib
#include <assert.h>
#include <cstdint>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
// system
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/ip.h>
// C++
#include <string>
#include <vector>
#include "hashtable.h"

const size_t k_max_msg = 32 << 20;

#define container_of(ptr, T, member) \
    ((T *)( (char *)ptr - offsetof(T, member) ))

struct Buffer {
  uint8_t *buffer_begin;
  uint8_t *buffer_end;
  uint8_t *data_begin;
  uint8_t *data_end;
};

struct Conn {
  int fd = -1;

  bool want_read = false;
  bool want_write = false;
  bool want_close = false;

  Buffer *incoming; //data to be parsed by application
  Buffer *outgoing; //data from the application
};

static struct {
  HMap db;
} g_data;

struct Entry {
  struct HNode node;
  std::string key;
  std::string value;
};

enum {
  RES_OK = 0,
  RES_ERR = 1,
  RES_NX = 2,
};

struct Response {
  uint32_t status = 0;
  std::vector<uint8_t> data;
};

static void msg(const char *msg) {
    fprintf(stderr, "%s\n", msg);
}

static void die(const char *msg) {
    int err = errno;
    fprintf(stderr, "[%d] %s\n", err, msg);
    abort();
}

static void fd_set_nb(int fd) {
  fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
}

static void buf_append(struct Buffer *buf, const uint8_t *data, size_t len) {
  size_t free_back = buf->buffer_end - buf->data_end;
  if(free_back >= len) {
    memcpy(buf->data_end, data, len);
    buf->data_end += len;
    return;
  }

  size_t data_size = buf->data_end - buf->data_begin;
  size_t free_front = buf->data_begin - buf->buffer_begin;

  if(free_front + free_back >= len) {
    memmove(buf->buffer_begin, buf->data_begin, data_size);
    buf->data_begin = buf->buffer_begin;
    buf->data_end = buf->data_begin + data_size;

    memcpy(buf->data_end, data, len);
    buf->data_end += len;
    return;
  }

  size_t capacity = buf->buffer_end - buf->buffer_begin;
  size_t need = data_size + len;
  size_t new_capacity = std::max(capacity * 2, need);

  uint8_t *new_buf = new uint8_t[new_capacity];
  memcpy(new_buf, buf->data_begin, data_size);

  delete[] buf->buffer_begin;

  buf->buffer_begin = new_buf;
  buf->buffer_end = new_buf + new_capacity;
  buf->data_begin = new_buf;
  buf->data_end = new_buf + data_size;

  memcpy(buf->data_end, data, len);
  buf->data_end += len;
}

static void buf_consume(struct Buffer *buf, size_t n) {
  buf->data_begin += n;
}

static Conn *handle_accept(int fd) {
  struct sockaddr_in client_addr = {};
  socklen_t addrlen = sizeof(client_addr);
  int connfd = accept(fd, (struct sockaddr *)&client_addr, &addrlen);
  if(connfd < 0) {
    return NULL;
  }
  
  fd_set_nb(connfd);
  Conn *conn = new Conn();
  conn->fd = connfd;
  conn->want_read = true;
  conn->incoming = new Buffer{};
  conn->outgoing = new Buffer{};
  return conn;
}

static bool read_u32(const uint8_t *&cur, const uint8_t *end, uint32_t &out){
  if(cur + 4 < end) {
    return false;
  }
  memcpy(&out, cur, 4);
  cur += 4;
  return true;
}

static bool read_str(const uint8_t *&cur, const uint8_t *end, size_t n, std::string &out) {
  if(cur + n > end){
    return false;
  }
  out.assign(cur, cur + n);
  cur += n;
  return true;
}

static int32_t parse_req(const uint8_t *data, size_t size, std::vector<std::string> &out) {
  const uint8_t *end = data + size;
  uint32_t nstr = 0;
  if(!read_u32(data, end, nstr)) {
    return -1;
  }
  if(nstr > k_max_msg) {
    return -1;
  }

  while(out.size() < nstr) {
    uint32_t len = 0;
    if(!read_u32(data, end, nstr)) {
      return -1;
    }
    out.push_back(std::string());
    if(!read_str(data, end, len, out.back())) {
      return -1;
    }
  }

  if(data != end) {
    return -1;
  }
  return 0;
}

static bool entry_eq(HNode *lhs, HNode *rhs) {
  struct Entry *le = container_of(lhs, struct Entry, node);
  struct Entry *re = container_of(rhs, struct Entry, node);
  return le->key == re->key;
}

static uint64_t str_hash(const uint8_t *data, size_t len) {
  uint32_t h = 0x811C9DC5;
  for(size_t i = 0; i < len; i++){
    h = (h + data[i]) * 0x01000193;
  }
  return h;
}

static void do_get(std::vector<std::string> &cmd, Response &out) {
  Entry key;
  key.key.swap(cmd[1]);
  key.node.hcode = str_hash((uint8_t *)key.key.data(), key.key.size());
  HNode *node = hm_lookup(&g_data.db, &key.node, &entry_eq);
  if(!node) {
    out.status = RES_NX;
    return;
  }
  const std::string &val = container_of(node, Entry, node)->value;
  assert(val.size() <= k_max_msg);
  out.data.assign(val.begin(), val.end());
}

static void do_set(std::vector<std::string> &cmd, Response &) {
  Entry key;
  key.key.swap(cmd[1]);
  key.node.hcode = str_hash((uint8_t *)key.key.data(), key.key.size());
  HNode *node = hm_lookup(&g_data.db, &key.node, &entry_eq);
  
  if(node) {
    container_of(node, Entry, node)->value.swap(cmd[2]);
  } else {
    Entry *ent = new Entry();
    ent->key.swap(key.key);
    ent->node.hcode = key.node.hcode;
    ent->value.swap(cmd[2]);
    hm_insert(&g_data.db, &ent->node);
  }
}

static void do_del(std::vector<std::string> &cmd, Response &) {
  Entry key;
  key.key.swap(cmd[1]);
  key.node.hcode = str_hash((uint8_t *)key.key.data(), key.key.size());
  HNode *node = hm_delete(&g_data.db, &key.node, &entry_eq);
  if(node) {
    delete container_of(node, Entry, node);
  }
}

static void do_request(std::vector<std::string> &cmd, Response &out) {
  if(cmd.size() == 2 && cmd[0] == "get") {
    do_get(cmd, out);
  } else if(cmd.size() == 3 && cmd[0] == "set") {
    do_set(cmd, out);
  } else if(cmd.size() == 2 && cmd[0] == "del") {
    do_del(cmd, out);
  } else {
    out.status = RES_ERR;
  }
}

static void make_response(const Response &resp, Buffer *out) {
  uint32_t resp_len = 4 + (uint32_t)resp.data.size();
  buf_append(out, (const uint8_t *)&resp_len, 4);
  buf_append(out, (const uint8_t *)&resp.status, 4);
  buf_append(out, resp.data.data(), resp.data.size());
}

static bool try_one_request(Conn *conn) {
  Buffer *in = conn->incoming;
  Buffer *out = conn->outgoing;
  if(in->data_end - in->data_begin < 4) {
    return false;
  }

  uint32_t len = 0;
  memcpy(&len, in->data_begin, 4);
  if(len > k_max_msg) {
    conn->want_close = true;
    return false;
  }

  if(4 + len > in->data_end - in->data_begin) {
    return false;
  }

  const uint8_t *request = in->data_begin;
  std::vector<std::string> cmd;
  if(parse_req(request, len, cmd) < 0) {
    conn->want_close = true;
    return false;
  }

  Response resp;
  do_request(cmd, resp);
  make_response(resp, out);

  buf_append(out, (const uint8_t *)&len, 4);
  buf_append(out, request + 4, len);

  buf_consume(in, 4 + len);
  
  return true;
}

static void do_something(int connfd) {
    char rbuf[64] = {};
    ssize_t n = read(connfd, rbuf, sizeof(rbuf) - 1);
    if (n < 0) {
        msg("read() error");
        return;
    }
    fprintf(stderr, "client says: %s\n", rbuf);

    char wbuf[] = "world";
    write(connfd, wbuf, strlen(wbuf));
}

static void handle_write(Conn *conn) {
  Buffer *out = conn->outgoing;
  assert(out->data_end - out->data_begin > 0);

  ssize_t rv = write(conn->fd, out->data_begin, out->data_end - out->data_begin);
  if(rv < 0 && errno == EAGAIN) {
    return;
  }

  if(rv < 0) {
    conn->want_close = true;
    return;
  }
  buf_consume(out, (size_t)rv);
  
  if(out->data_end - out->data_begin == 0) {
    conn->want_read = true;
    conn->want_write = false;
  }
}

static void handle_read(Conn *conn) {
  uint8_t buf[64 * 1024];
  ssize_t rv = read(conn->fd, buf, sizeof(buf));

  if(rv <= 0) {
    conn->want_close = true;
    return;
  }
  buf_append(conn->incoming, buf, (size_t)rv);
  while(try_one_request(conn)) {}

  Buffer *out = conn->outgoing;
  if(out->data_end - out->data_begin > 0) {
    conn->want_read = false;
    conn->want_write = true;

    return handle_write(conn);
  }
}

static int32_t read_full(int fd, char *buf, size_t n){
  while(n > 0) {
    ssize_t rv = read(fd, buf, n);
    if(rv <= 0){
      return - 1;
    }
    
    assert((size_t)rv <= n);
    n -= (size_t)rv;
    buf += rv;
  }

  return 0;
}

static int32_t write_full(int fd, const char *buf, size_t n){
  while(n > 0) {
    ssize_t rv = write(fd, buf, n);
    if(rv <= 0){
      return -1;
    }
    assert((size_t)rv <= n);
    n -= (size_t)rv;
    buf += rv;
  }
  return 0;
}

static int32_t one_request(int connfd) {
  char rbuf[4 + k_max_msg];
  errno = 0;
  int32_t err = read_full(connfd, rbuf, 4);
  if(err) {
    msg(errno == 0 ? "EOF" : "read() error");
    return err;
  }
  uint32_t len = 0;
  memcpy(&len, rbuf, 4);
  if(len > k_max_msg) {
    msg("too long");
    return -1;
  }

  err = read_full(connfd, &rbuf[4], len);
  if(err) {
    msg("read() error");
    return err;
  }

  printf("client says: %.*s\n", len, &rbuf[4]);
  const char reply[] = "world";
  char wbuf[4 + sizeof(reply)];
  len = (uint32_t)strlen(reply);
  memcpy(wbuf, &len, 4);
  memcpy(&wbuf[4], reply, len);
  return write_full(connfd, wbuf, len + 4);
}

int main() {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        die("socket()");
    }

    int val = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &val, sizeof(val));

    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = ntohs(1234);
    addr.sin_addr.s_addr = ntohl(0);
    int rv = bind(fd, (const struct sockaddr *)&addr, sizeof(addr));
    if (rv) {
        die("bind()");
    }

    rv = listen(fd, SOMAXCONN);
    if (rv) {
        die("listen()");
    }
    
    std::vector<Conn *> fd2conn;
    std::vector<struct pollfd> poll_args;

    while(true) {
      poll_args.clear();
      struct pollfd pfd = {fd, POLLIN, 0};
      poll_args.push_back(pfd);

      for(Conn *conn : fd2conn) {
        if(!conn) {
          continue;
        }
        struct pollfd pfd = {conn->fd, POLLERR, 0};
        if (conn->want_read) {
          pfd.events |= POLLIN;
        } 
        if (conn->want_write) {
          pfd.events |= POLLOUT;
        }

        poll_args.push_back(pfd);
      }

      int rv = poll(poll_args.data(), (nfds_t)poll_args.size(), -1);
      if(rv < 0) {
        die("poll");
      }
      
      if(poll_args[0].revents) {
        if(Conn *conn = handle_accept(fd)) {
          if(fd2conn.size() <= (size_t)conn->fd) {
            fd2conn.resize(conn->fd + 1);
          }
          fd2conn[conn->fd] = conn;
        }
      }

      for(size_t i = 1; i < poll_args.size(); ++i) {
        uint32_t ready = poll_args[i].revents;
        Conn *conn = fd2conn[poll_args[i].fd];
        if(ready & POLLIN) {
          handle_read(conn);
        }
        if(ready & POLLOUT) {
          handle_write(conn);
        }
        if((ready & POLLERR) || conn->want_close) {
          (void)close(conn->fd);
          fd2conn[conn->fd] = NULL;
          delete conn;
        }
      }
    }
    return 0;
}
