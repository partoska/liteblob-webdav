/*
 * LiteBlob WebDAV plugin - Stores LiteBlob objects on a WebDAV server.
 * Copyright (C) 2026 Fabrika Charvat s.r.o. All rights reserved.
 * Developed by Partoska Laboratory team, <https://lab.partoska.com>
 *
 * MIT License
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to
 * deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
 * sell copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 *
 * You can contact the author(s) via email at ask <at> partoska.com.
 */

#ifndef LB_WEBDAV_HTTP_HPP_
#define LB_WEBDAV_HTTP_HPP_

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 * Includes
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

// A small HTTP client on libcurl. Requests run on pooled connections (one
// curl multi handle with one easy handle each), so connections and TLS
// sessions are reused. A transfer is driven by its caller: it makes
// progress only inside start(), send(), read() and finish(), and pauses
// curl instead of buffering, so bodies stream in bounded memory without
// extra threads.

#include <curl/curl.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 * Definitions
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

namespace lbdav
{

// Settings shared by every request of a client.
struct client_options
{
  std::string username;
  std::string password;
  std::string auth = "basic"; // basic, digest or any.
  std::string ca_file;        // Extra CA bundle; empty for the system's.
  long connect_timeout_ms = 10000;
  long low_speed_time_s = 60; // Abort after this long below 1 byte/s.
  int retries = 3;            // Retries of a simple request that failed
                              // in a way that is safe to repeat.
  // Told about every retry (method, URL, reason); may be empty.
  std::function<void (const std::string &)> on_retry;
};

// A PUT onto live metadata has the same retry rules as the MOVE that
// normally publishes it. A gateway error can hide a successful write.
enum class retry_mode
{
  normal,
  publish
};

bool retryable (std::string_view method, long status, CURLcode code,
                retry_mode mode = retry_mode::normal);

// Creates a private file for a seekable upload. Closing it releases the
// space even if the process exits in the middle of an upload.
struct close_spool
{
  void
  operator() (std::FILE *file) const noexcept
  {
    std::fclose (file);
  }
};
using spool_file = std::unique_ptr<std::FILE, close_spool>;
spool_file open_spool (const std::filesystem::path &path);

class transfer;

// Connection pool and settings; thread-safe.
class client
{
public:
  explicit client (client_options options);
  ~client ();
  client (const client &) = delete;
  client &operator= (const client &) = delete;

  // Result of a simple request.
  struct reply
  {
    long status = 0;   // HTTP status; 0 when no response came.
    std::string body;  // The response body (2xx only), up to the limit.
    std::string error; // curl's error text when the request failed.
    CURLcode code = CURLE_OK;
    std::optional<std::uint64_t> length; // Content-Length.
    std::int64_t mtime = -1; // Last-Modified, seconds since the epoch.
  };

  // How often a failed request that is safe to repeat is tried again.
  int
  retries () const
  {
    return _options.retries;
  }

  // Runs a request with an optional body from memory.
  reply request (std::string_view method, const std::string &url,
                 const std::vector<std::string> &headers = {},
                 const std::string *body = nullptr,
                 std::size_t max_body = 1024 * 1024,
                 retry_mode mode = retry_mode::normal);

private:
  friend class transfer;

  struct conn
  {
    CURLM *multi = nullptr;
    CURL *easy = nullptr;
  };

  conn *acquire ();
  void release (conn *c);
  void configure (CURL *easy);

  static void lock (CURL *, curl_lock_data data, curl_lock_access, void *self);
  static void unlock (CURL *, curl_lock_data data, void *self);

  client_options _options;
  CURLSH *_share = nullptr;
  std::array<std::mutex, CURL_LOCK_DATA_LAST> _share_locks;
  std::mutex _pool_mutex;
  std::vector<conn *> _pool;
};

// One request. Set it up, start() it, then drive it.
class transfer
{
public:
  transfer (client &c, std::string_view method, std::string url);
  ~transfer ();
  transfer (const transfer &) = delete;
  transfer &operator= (const transfer &) = delete;

  // Adds a request header line ("Name: value").
  void header (const std::string &line);

  // The request body comes from memory, from a seekable stream of a known
  // size, or in pieces through send() (chunked: size unknown).
  void body (std::string data);
  void body (std::FILE *in, std::uint64_t size);
  void body_stream ();

  // The response body is kept (up to max bytes; more fails the request),
  // handed to fn (false stops the transfer), or read with read() through
  // a buffer of the given size. By default it is dropped.
  void collect (std::size_t max);
  void sink (std::function<bool (std::string_view)> fn);
  void stream (std::size_t buffer);

  // Sets the transfer up and begins; false when curl refused it.
  bool start ();

  // Runs until the first byte of the response body is in, or the end.
  void wait_response ();

  // Hands data to a body_stream() upload; false when the transfer ended.
  bool send (std::string_view data);

  // Reads up to size bytes of a stream() response; 0 at the end.
  std::size_t read (char *buffer, std::size_t size);

  // Ends the request body (for body_stream()) and runs to the end.
  void finish ();

  bool
  done () const
  {
    return _done;
  }
  // True when curl finished without an error (any HTTP status).
  bool
  ok () const
  {
    return _done && _result == CURLE_OK;
  }
  CURLcode
  code () const
  {
    return _result;
  }
  // True when sink() stopped the transfer.
  bool
  stopped () const
  {
    return _stopped;
  }
  long
  status () const
  {
    return _status;
  }
  std::string error () const;
  const std::string &
  response () const
  {
    return _in;
  }
  std::optional<std::uint64_t>
  content_length () const
  {
    return _length;
  }
  std::int64_t mtime () const;
  std::uint64_t
  sent () const
  {
    return _sent;
  }

private:
  enum class out_mode
  {
    none,
    memory,
    file,
    stream
  };
  enum class in_mode
  {
    drop,
    collect,
    sink,
    stream
  };

  template <class Pred> void pump (Pred pred);
  void resume ();
  bool
  success_status () const
  {
    return _status >= 200 && _status < 300;
  }

  static std::size_t on_header (char *data, std::size_t size, std::size_t n,
                                void *self);
  static std::size_t on_write (char *data, std::size_t size, std::size_t n,
                               void *self);
  static std::size_t on_read (char *data, std::size_t size, std::size_t n,
                              void *self);
  static int on_seek (void *self, curl_off_t offset, int origin);

  client &_client;
  client::conn *_conn = nullptr;
  std::string _method;
  std::string _url;
  curl_slist *_headers = nullptr;

  out_mode _out = out_mode::none;
  std::string _out_data;
  std::size_t _out_pos = 0;
  std::FILE *_out_file = nullptr;
  std::uint64_t _out_size = 0;
  std::string_view _pending;
  bool _eof = false;
  std::uint64_t _sent = 0;

  in_mode _in_mode = in_mode::drop;
  std::size_t _in_max = 0;
  std::function<bool (std::string_view)> _sink;
  std::string _in;
  std::size_t _in_pos = 0;

  bool _paused = false;
  bool _started = false;
  bool _done = false;
  bool _stopped = false;
  bool _too_big = false;
  CURLcode _result = CURLE_OK;
  long _status = 0;
  std::optional<std::uint64_t> _length;
  char _error[CURL_ERROR_SIZE] = {};
};

} // namespace lbdav

#endif
