/**
 * End-to-end tests of i3ipc::connection against a fake i3 (a unix socket server in a thread).
 *
 * Plain C++11 without any test framework, so they can run everywhere (see WITH_TESTS in CMakeLists.txt).
 * The exit code is the number of failed checks (capped at 255).
 */

#include <i3ipc++/ipc.hpp>

#include <cstring>
#include <functional>
#include <iostream>
#include <string>
#include <thread>
#include <utility>

extern "C" {
#include <signal.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
}

static int g_failed = 0;

#define CHECK(COND)                                                                       \
  do {                                                                                    \
    if (!(COND)) {                                                                        \
      ++g_failed;                                                                         \
      std::cerr << __FILE__ << ':' << __LINE__ << ": CHECK failed: " #COND << std::endl; \
    }                                                                                     \
  } while (0)

/// Run EXPR and check that it throws EXC
#define CHECK_THROWS(EXPR, EXC)                                                                               \
  do {                                                                                                        \
    bool thrown = false;                                                                                      \
    try {                                                                                                     \
      EXPR;                                                                                                   \
    } catch (const EXC&) {                                                                                    \
      thrown = true;                                                                                          \
    } catch (const std::exception& e) {                                                                       \
      std::cerr << __FILE__ << ':' << __LINE__ << ": unexpected exception: " << e.what() << std::endl;        \
    }                                                                                                         \
    CHECK(thrown);                                                                                            \
  } while (0)

namespace {

const uint32_t EVENT = 0x80000000u;

void put_u32(std::string& s, uint32_t v) {
  s.append(reinterpret_cast<const char*>(&v), sizeof(v));
}

void write_all(int fd, const std::string& data) {
  size_t done = 0;
  while (done < data.size()) {
    ssize_t n = send(fd, data.data() + done, data.size() - done, MSG_NOSIGNAL);
    if (n <= 0)
      return; // the client is gone
    done += static_cast<size_t>(n);
  }
}

bool read_all(int fd, void* out, size_t count) {
  size_t done = 0;
  while (done < count) {
    ssize_t n = read(fd, static_cast<char*>(out) + done, count - done);
    if (n <= 0)
      return false;
    done += static_cast<size_t>(n);
  }
  return true;
}

/// Send a message (a header and a payload)
void send_msg(int fd, uint32_t type, const std::string& payload) {
  std::string m = "i3-ipc";
  put_u32(m, static_cast<uint32_t>(payload.size()));
  put_u32(m, type);
  write_all(fd, m + payload);
}

/// Receive a message of the client. Returns false on EOF
bool recv_msg(int fd, uint32_t& type, std::string& payload) {
  char h[14];
  if (!read_all(fd, h, sizeof(h)))
    return false;
  uint32_t size;
  memcpy(&size, h + 6, 4);
  memcpy(&type, h + 10, 4);
  payload.assign(size, '\0');
  return size == 0 || read_all(fd, &payload[0], size);
}

class fake_i3 {
 public:
  /// @param handler is run in a thread and gets the listening socket. It must accept as many clients as it expects
  explicit fake_i3(std::function<void(int)> handler) {
    char tmpl[] = "/tmp/i3ipcpp-test-XXXXXX";
    if (!mkdtemp(tmpl)) {
      perror("mkdtemp");
      exit(255);
    }
    m_dir = tmpl;
    m_path = m_dir + "/sock";

    m_listen = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, m_path.c_str(), sizeof(addr.sun_path) - 1);
    if (bind(m_listen, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0 || listen(m_listen, 4) != 0) {
      perror("bind/listen");
      exit(255);
    }
    m_thread = std::thread([this, handler]() { handler(m_listen); });
  }

  ~fake_i3() {
    // Unblock a handler which waits in accept()
    shutdown(m_listen, SHUT_RDWR);
    close(m_listen);
    if (m_thread.joinable())
      m_thread.join();
    unlink(m_path.c_str());
    rmdir(m_dir.c_str());
  }

  const std::string& path() const { return m_path; }

 private:
  std::string m_dir, m_path;
  int m_listen;
  std::thread m_thread;
};

std::string node(const std::string& extra = std::string()) {
  return "{\"id\":1,\"window\":0,\"name\":\"n\",\"type\":\"con\",\"border\":\"normal\",\"current_border_width\":-1,"
         "\"layout\":\"splith\",\"percent\":null,\"rect\":{\"x\":-5,\"y\":0,\"width\":1,\"height\":1},"
         "\"window_rect\":{\"x\":0,\"y\":0,\"width\":1,\"height\":1},\"deco_rect\":{\"x\":0,\"y\":0,\"width\":1,"
         "\"height\":1},\"geometry\":{\"x\":0,\"y\":0,\"width\":1,\"height\":1},\"urgent\":false,\"focused\":false," +
         extra + "}";
}

/// Answer requests of a single client with the given function until it disconnects
void serve(int listen_fd, const std::function<std::string(uint32_t, const std::string&)>& answer) {
  int c = accept(listen_fd, nullptr, nullptr);
  if (c < 0)
    return;
  uint32_t type;
  std::string payload;
  while (recv_msg(c, type, payload)) {
    send_msg(c, type, answer(type, payload));
  }
  close(c);
}

void test_requests() {
  fake_i3 srv([](int l) {
    serve(l, [](uint32_t type, const std::string& payload) -> std::string {
      switch (type) {
        case 0: // COMMAND
          return payload == "ok" ? "[{\"success\":true}]"
                                 : "[{\"success\":true},{\"success\":false,\"error\":\"nope\"}]";
        case 1: // GET_WORKSPACES
          return "[{\"num\":1,\"name\":\"1\",\"visible\":true,\"focused\":true,\"urgent\":false,\"rect\":{\"x\":0,"
                 "\"y\":0,\"width\":1,\"height\":1},\"output\":\"o\"},{\"num\":\"bad\"}]";
        case 3: // GET_OUTPUTS
          return "[{\"name\":\"o\",\"active\":true,\"primary\":true,\"current_workspace\":null,\"rect\":{\"x\":0,"
                 "\"y\":0,\"width\":1,\"height\":1}}]";
        case 4: // GET_TREE
          return node("\"layout_dummy\":0,\"nodes\":[" + node("\"floating_nodes\":[" + node() + "]") + "]," +
                      "\"window_properties\":{\"class\":\"cls\",\"instance\":\"ins\",\"title\":\"t\"}");
        case 6: // GET_BAR_CONFIG
          if (payload == "bottom")
            return "{\"id\":\"bottom\",\"mode\":\"dock\",\"position\":\"bottom\",\"colors\":{\"background\":\"#00ff00\"}}";
          if (payload == "badcolor")
            return "{\"id\":\"b\",\"mode\":\"dock\",\"position\":\"top\",\"colors\":{\"background\":\"nope\"}}";
          return "[\"bottom\"]";
        case 7: // GET_VERSION
          return "{\"major\":4,\"minor\":\"x\",\"patch\":0,\"human_readable\":\"4\",\"loaded_config_file_name\":\"\"}";
      }
      return "{}";
    });
  });

  i3ipc::connection conn(srv.path());

  CHECK(conn.send_command("ok"));
  CHECK(!conn.send_command("two")); // the second command of the line failed

  // A value of a wrong type must be reported as an ipc_error, not as an exception of jsoncpp
  CHECK_THROWS(conn.get_workspaces(), i3ipc::invalid_reply_payload_error);
  CHECK_THROWS(conn.get_version(), i3ipc::invalid_reply_payload_error);

  auto outputs = conn.get_outputs();
  CHECK(outputs.size() == 1 && outputs[0]->primary && outputs[0]->current_workspace.empty());

  auto tree = conn.get_tree();
  CHECK(tree && tree->window_properties.xclass == "cls" && tree->window_properties.title == "t");
  CHECK(tree && tree->rect.x == -5 && tree->current_border_width == -1);
  CHECK(tree && tree->nodes.size() == 1 && tree->nodes.front()->floating_nodes.size() == 1);

  CHECK(conn.get_bar_configs_list().size() == 1);
  auto bc = conn.get_bar_config("bottom");
  CHECK(bc && bc->position == i3ipc::Position::BOTTOM && bc->colors.at("background") == 0x00ff00);
  CHECK_THROWS(conn.get_bar_config("badcolor"), i3ipc::invalid_reply_payload_error);
}

void test_broken_replies() {
  // Wrong magic, a huge payload, a reply cut in the middle, and a reply of another type
  fake_i3 srv([](int l) {
    for (int i = 0; i < 4; i++) {
      int c = accept(l, nullptr, nullptr);
      if (c < 0)
        return;
      uint32_t type;
      std::string payload;
      if (recv_msg(c, type, payload)) {
        std::string m;
        switch (i) {
          case 0:
            m = "i3-xxx";
            put_u32(m, 2);
            put_u32(m, type);
            m += "[]";
            break;
          case 1:
            m = "i3-ipc";
            put_u32(m, 0xfffffff0u);
            put_u32(m, type);
            break;
          case 2:
            m = "i3-ipc";
            put_u32(m, 100);
            put_u32(m, type);
            m += "[]"; // 98 bytes are missing, then the connection is closed
            break;
          case 3:
            m = "i3-ipc";
            put_u32(m, 2);
            put_u32(m, type + 1);
            m += "[]";
            break;
        }
        write_all(c, m);
      }
      close(c);
    }
  });

  {
    i3ipc::connection conn(srv.path());
    CHECK_THROWS(conn.get_workspaces(), i3ipc::invalid_header_error);
  }
  {
    i3ipc::connection conn(srv.path());
    CHECK_THROWS(conn.get_workspaces(), i3ipc::invalid_header_error);
  }
  {
    i3ipc::connection conn(srv.path());
    CHECK_THROWS(conn.get_workspaces(), i3ipc::eof_error);
  }
  {
    i3ipc::connection conn(srv.path());
    CHECK_THROWS(conn.get_workspaces(), i3ipc::invalid_header_error);
  }
}

void test_connect_errors() {
  CHECK_THROWS(i3ipc::connection("/nonexistent/i3ipcpp/socket"), i3ipc::errno_error);
  CHECK_THROWS(i3ipc::connection(std::string(200, 'a')), i3ipc::ipc_error); // does not fit into sockaddr_un
}

void test_events() {
  fake_i3 srv([](int l) {
    int main_c = accept(l, nullptr, nullptr);
    if (main_c < 0)
      return;

    // 1st event connection: subscribe, then a bunch of different messages and a disconnect
    int c = accept(l, nullptr, nullptr);
    if (c < 0)
      return;
    uint32_t type;
    std::string payload;
    if (!recv_msg(c, type, payload) || type != 2 || payload != "[\"workspace\",\"mode\"]")
      std::cerr << "unexpected subscribe request: " << payload << std::endl;
    send_msg(c, 2, "{\"success\":true}");
    send_msg(c, EVENT | 0, "{\"change\":\"focus\",\"current\":{\"num\":2,\"name\":\"2\"}}");
    send_msg(c, EVENT | 40, "{}"); // unknown event, must be skipped
    send_msg(c, 1, "[]");          // not an event at all, must be skipped
    send_msg(c, EVENT | 2, "{\"change\":\"resize\",\"pango_markup\":false}");
    send_msg(c, EVENT | 0, "{\"change\":\"focus\",\"current\":{\"num\":\"bad\"}}");
    send_msg(c, EVENT | 0, "{\"change\":\"whatever\"}");
    close(c);

    // 2nd one: the client has to reconnect and subscribe once again by itself
    c = accept(l, nullptr, nullptr);
    if (c < 0)
      return;
    if (recv_msg(c, type, payload))
      send_msg(c, 2, "{\"success\":true}");
    send_msg(c, EVENT | 2, "{\"change\":\"default\",\"pango_markup\":true}");
    recv_msg(c, type, payload); // wait for the client to go away
    close(c);
    close(main_c);
  });

  i3ipc::connection conn(srv.path());
  int workspace_events = 0, mode_events = 0;
  std::string last_mode;
  conn.on_workspace_event = [&](const i3ipc::workspace_event_t& ev) {
    workspace_events++;
    CHECK(ev.type == i3ipc::WorkspaceEventType::FOCUS && ev.current && ev.current->num == 2);
  };
  conn.on_mode_event = [&](const i3ipc::mode_t& m) {
    mode_events++;
    last_mode = m.change;
  };
  CHECK(conn.subscribe(i3ipc::ET_WORKSPACE | i3ipc::ET_MODE));

  CHECK(!conn.handle_event()); // workspace event
  CHECK(workspace_events == 1);
  CHECK(!conn.handle_event()); // unknown event is skipped
  CHECK(!conn.handle_event()); // a reply is skipped
  CHECK(workspace_events == 1 && mode_events == 0);
  CHECK(!conn.handle_event()); // mode event
  CHECK(mode_events == 1 && last_mode == "resize");
  CHECK_THROWS(conn.handle_event(), i3ipc::invalid_reply_payload_error); // a malformed workspace
  CHECK(!conn.handle_event());                                           // unknown "change" is skipped
  CHECK(workspace_events == 1);
  CHECK_THROWS(conn.handle_event(), i3ipc::eof_error); // i3 has gone away

  CHECK(!conn.handle_event()); // reconnected and subscribed again
  CHECK(mode_events == 2 && last_mode == "default");
}

} // namespace

int main() {
  signal(SIGPIPE, SIG_IGN); // the fake server must not die if a client disconnects early
  test_requests();
  test_broken_replies();
  test_connect_errors();
  test_events();
  if (g_failed == 0) {
    std::cout << "All checks passed" << std::endl;
  }
  return g_failed > 255 ? 255 : g_failed;
}
