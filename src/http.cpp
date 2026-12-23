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

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 * Includes
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

#include "http.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <thread>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <io.h>
#include <share.h>
#else
#include <unistd.h>
#endif

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 * Definitions
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

namespace lbdav
{

namespace
{

// Idle connections kept for reuse.
constexpr std::size_t MAX_IDLE = 32;

std::once_flag curl_initialized;

bool
starts_with_nocase (std::string_view s, std::string_view prefix)
{
  if (s.size () < prefix.size ())
    {
      return false;
    }
  for (std::size_t i = 0; i < prefix.size (); ++i)
    {
      const char a = s[i] >= 'A' && s[i] <= 'Z'
                         ? static_cast<char> (s[i] - 'A' + 'a')
                         : s[i];
      if (a != prefix[i])
        {
          return false;
        }
    }
  return true;
}

} // namespace

spool_file
open_spool (const std::filesystem::path &path)
{
  spool_file file;
#ifdef _WIN32
  int fd = -1;
  if (_wsopen_s (&fd, path.c_str (),
                 _O_RDWR | _O_BINARY | _O_CREAT | _O_EXCL | _O_TEMPORARY
                     | _O_NOINHERIT,
                 _SH_DENYRW, _S_IREAD | _S_IWRITE)
      == 0)
    {
      file.reset (_fdopen (fd, "w+b"));
      if (!file)
        {
          _close (fd);
        }
    }
#else
  const int fd = ::open (path.c_str (), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC,
                         S_IRUSR | S_IWUSR);
  if (fd >= 0)
    {
      // Keep only the descriptor. Never reopen the file by name.
      if (::unlink (path.c_str ()) == 0)
        {
          file.reset (::fdopen (fd, "w+b"));
        }
      if (!file)
        {
          ::close (fd);
        }
    }
#endif
  return file;
}

bool
retryable (std::string_view method, long status, CURLcode code,
           retry_mode mode)
{
  const bool repeatable = method == "GET" || method == "HEAD"
                          || method == "PROPFIND"
                          || (method == "PUT" && mode == retry_mode::normal)
                          || method == "MKCOL";
  if (code != CURLE_OK)
    {
      switch (code)
        {
        case CURLE_COULDNT_RESOLVE_HOST:
        case CURLE_COULDNT_CONNECT:
        case CURLE_SSL_CONNECT_ERROR:
          return true; // Nothing was sent.
        case CURLE_OPERATION_TIMEDOUT:
        case CURLE_SEND_ERROR:
        case CURLE_RECV_ERROR:
        case CURLE_GOT_NOTHING:
        case CURLE_PARTIAL_FILE:
        case CURLE_HTTP2:
        case CURLE_HTTP2_STREAM:
          return repeatable;
        default:
          return false;
        }
    }
  // Some servers make new files and folders visible only after a
  // moment: a MOVE of a file just uploaded, or into a folder just made, can
  // see 404 first.
  if (method == "MOVE" && status == 404)
    {
      return true;
    }
  switch (status)
    {
    case 403: // Some servers refuse everything for a while when throttling.
    case 409:
    case 429:
      return true;
    case 500:
    case 502:
    case 503:
    case 504:
      // Let the host check an uncertain publication. A later refusal
      // would make it discard the body that the new metadata names.
      return repeatable;
    default:
      return false;
    }
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 * Definitions - client
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

client::client (client_options options) : _options (std::move (options))
{
  std::call_once (curl_initialized,
                  [] { curl_global_init (CURL_GLOBAL_DEFAULT); });
  // DNS answers and TLS sessions are shared between connections; the
  // connections themselves stay in their own multi handles.
  _share = curl_share_init ();
  if (_share == nullptr)
    {
      throw std::runtime_error ("cannot initialize libcurl");
    }
  curl_share_setopt (_share, CURLSHOPT_LOCKFUNC, &client::lock);
  curl_share_setopt (_share, CURLSHOPT_UNLOCKFUNC, &client::unlock);
  curl_share_setopt (_share, CURLSHOPT_USERDATA, this);
  curl_share_setopt (_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
  curl_share_setopt (_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
}

client::~client ()
{
  for (conn *c : _pool)
    {
      curl_easy_cleanup (c->easy);
      curl_multi_cleanup (c->multi);
      delete c;
    }
  curl_share_cleanup (_share);
  std::fill (_options.password.begin (), _options.password.end (), '\0');
}

void
client::lock (CURL *, curl_lock_data data, curl_lock_access, void *self)
{
  static_cast<client *> (self)->_share_locks[data].lock ();
}

void
client::unlock (CURL *, curl_lock_data data, void *self)
{
  static_cast<client *> (self)->_share_locks[data].unlock ();
}

client::conn *
client::acquire ()
{
  {
    std::lock_guard<std::mutex> guard (_pool_mutex);
    if (!_pool.empty ())
      {
        conn *c = _pool.back ();
        _pool.pop_back ();
        return c;
      }
  }
  auto c = std::make_unique<conn> ();
  c->multi = curl_multi_init ();
  c->easy = curl_easy_init ();
  if (c->multi == nullptr || c->easy == nullptr)
    {
      curl_easy_cleanup (c->easy);
      curl_multi_cleanup (c->multi);
      return nullptr;
    }
  return c.release ();
}

void
client::release (conn *c)
{
  {
    std::lock_guard<std::mutex> guard (_pool_mutex);
    if (_pool.size () < MAX_IDLE)
      {
        _pool.push_back (c);
        return;
      }
  }
  curl_easy_cleanup (c->easy);
  curl_multi_cleanup (c->multi);
  delete c;
}

void
client::configure (CURL *easy)
{
  curl_easy_setopt (easy, CURLOPT_SHARE, _share);
  curl_easy_setopt (easy, CURLOPT_NOSIGNAL, 1L);
#if LIBCURL_VERSION_NUM >= 0x075500
  curl_easy_setopt (easy, CURLOPT_PROTOCOLS_STR, "http,https");
#else
  curl_easy_setopt (easy, CURLOPT_PROTOCOLS,
                    static_cast<long> (CURLPROTO_HTTP | CURLPROTO_HTTPS));
#endif
  curl_easy_setopt (easy, CURLOPT_CONNECTTIMEOUT_MS,
                    _options.connect_timeout_ms);
  curl_easy_setopt (easy, CURLOPT_LOW_SPEED_LIMIT, 1L);
  curl_easy_setopt (easy, CURLOPT_LOW_SPEED_TIME, _options.low_speed_time_s);
  curl_easy_setopt (easy, CURLOPT_TCP_KEEPALIVE, 1L);
  curl_easy_setopt (easy, CURLOPT_USERAGENT,
                    "liteblob-webdav/" LB_WEBDAV_VERSION);
  curl_easy_setopt (easy, CURLOPT_FILETIME, 1L);
  if (!_options.username.empty ())
    {
      curl_easy_setopt (easy, CURLOPT_USERNAME, _options.username.c_str ());
      curl_easy_setopt (easy, CURLOPT_PASSWORD, _options.password.c_str ());
      long auth = CURLAUTH_BASIC;
      if (_options.auth == "digest")
        {
          auth = CURLAUTH_DIGEST;
        }
      else if (_options.auth == "any")
        {
          auth = CURLAUTH_ANY;
        }
      curl_easy_setopt (easy, CURLOPT_HTTPAUTH, auth);
    }
  if (!_options.ca_file.empty ())
    {
      curl_easy_setopt (easy, CURLOPT_CAINFO, _options.ca_file.c_str ());
    }
}

client::reply
client::request (std::string_view method, const std::string &url,
                 const std::vector<std::string> &headers,
                 const std::string *body, std::size_t max_body,
                 retry_mode mode)
{
  for (int attempt = 0;; ++attempt)
    {
      transfer t (*this, method, url);
      for (const auto &h : headers)
        {
          t.header (h);
        }
      if (body != nullptr)
        {
          t.body (*body);
        }
      t.collect (max_body);
      reply r;
      if (!t.start ())
        {
          r.error = t.error ();
          r.code = CURLE_FAILED_INIT;
          return r;
        }
      t.finish ();
      r.code = t.code ();
      r.status = t.ok () ? t.status () : 0;
      r.error = t.ok () ? std::string () : t.error ();
      if (attempt < _options.retries
          && retryable (method, r.status, r.code, mode))
        {
          if (_options.on_retry)
            {
              _options.on_retry (std::string (method) + " " + url + " after "
                                 + (r.status != 0
                                        ? "HTTP " + std::to_string (r.status)
                                        : r.error));
            }
          // 0.25 s, 1 s, 4 s, 16 s, 64 s, 256 s.
          std::this_thread::sleep_for (std::chrono::milliseconds (250)
                                       * (1 << (2 * attempt)));
          continue;
        }
      if (r.status >= 200 && r.status < 300)
        {
          r.body = t.response ();
        }
      r.length = t.content_length ();
      r.mtime = t.mtime ();
      return r;
    }
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 * Definitions - transfer
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

transfer::transfer (client &c, std::string_view method, std::string url)
    : _client (c), _method (method), _url (std::move (url))
{
}

transfer::~transfer ()
{
  if (_conn != nullptr)
    {
      // Removing an unfinished transfer closes its connection.
      curl_multi_remove_handle (_conn->multi, _conn->easy);
      _client.release (_conn);
    }
  curl_slist_free_all (_headers);
}

void
transfer::header (const std::string &line)
{
  curl_slist *next = curl_slist_append (_headers, line.c_str ());
  if (next == nullptr)
    {
      throw std::bad_alloc ();
    }
  _headers = next;
}

void
transfer::body (std::string data)
{
  _out = out_mode::memory;
  _out_data = std::move (data);
  _out_size = _out_data.size ();
}

void
transfer::body (std::FILE *in, std::uint64_t size)
{
  _out = out_mode::file;
  _out_file = in;
  _out_size = size;
}

void
transfer::body_stream ()
{
  _out = out_mode::stream;
}

void
transfer::collect (std::size_t max)
{
  _in_mode = in_mode::collect;
  _in_max = max;
}

void
transfer::sink (std::function<bool (std::string_view)> fn)
{
  _in_mode = in_mode::sink;
  _sink = std::move (fn);
}

void
transfer::stream (std::size_t buffer)
{
  _in_mode = in_mode::stream;
  _in_max = buffer;
}

bool
transfer::start ()
{
  _conn = _client.acquire ();
  if (_conn == nullptr)
    {
      std::snprintf (_error, sizeof _error, "cannot initialize libcurl");
      _done = true;
      _result = CURLE_FAILED_INIT;
      return false;
    }
  CURL *e = _conn->easy;
  curl_easy_reset (e);
  _client.configure (e);
  curl_easy_setopt (e, CURLOPT_URL, _url.c_str ());
  curl_easy_setopt (e, CURLOPT_ERRORBUFFER, _error);
  curl_easy_setopt (e, CURLOPT_HEADERFUNCTION, &transfer::on_header);
  curl_easy_setopt (e, CURLOPT_HEADERDATA, this);
  curl_easy_setopt (e, CURLOPT_WRITEFUNCTION, &transfer::on_write);
  curl_easy_setopt (e, CURLOPT_WRITEDATA, this);

  if (_method == "PUT")
    {
      curl_easy_setopt (e, CURLOPT_UPLOAD, 1L);
      // Servers that do not answer 100-continue would cost a second each.
      header ("Expect:");
    }
  else if (_method == "HEAD")
    {
      curl_easy_setopt (e, CURLOPT_NOBODY, 1L);
    }
  else if (_method != "GET")
    {
      curl_easy_setopt (e, CURLOPT_CUSTOMREQUEST, _method.c_str ());
    }
  if (_out != out_mode::none)
    {
      curl_easy_setopt (e, CURLOPT_READFUNCTION, &transfer::on_read);
      curl_easy_setopt (e, CURLOPT_READDATA, this);
      curl_easy_setopt (e, CURLOPT_SEEKFUNCTION, &transfer::on_seek);
      curl_easy_setopt (e, CURLOPT_SEEKDATA, this);
      if (_out != out_mode::stream)
        {
          const auto size = static_cast<curl_off_t> (_out_size);
          if (_method == "PUT")
            {
              curl_easy_setopt (e, CURLOPT_INFILESIZE_LARGE, size);
            }
          else
            {
              // A body on another method (PROPFIND): sent like a POST body.
              curl_easy_setopt (e, CURLOPT_POST, 1L);
              curl_easy_setopt (e, CURLOPT_POSTFIELDSIZE_LARGE, size);
            }
        }
    }
  curl_easy_setopt (e, CURLOPT_HTTPHEADER, _headers);

  if (curl_multi_add_handle (_conn->multi, e) != CURLM_OK)
    {
      std::snprintf (_error, sizeof _error, "cannot start the request");
      _done = true;
      _result = CURLE_FAILED_INIT;
      return false;
    }
  _started = true;
  return true;
}

template <class Pred>
void
transfer::pump (Pred pred)
{
  while (_started && !_done)
    {
      int running = 0;
      curl_multi_perform (_conn->multi, &running);
      int left = 0;
      while (CURLMsg *msg = curl_multi_info_read (_conn->multi, &left))
        {
          if (msg->msg == CURLMSG_DONE)
            {
              _result = msg->data.result;
              _done = true;
              long code = 0;
              curl_easy_getinfo (_conn->easy, CURLINFO_RESPONSE_CODE, &code);
              _status = code;
            }
        }
      if (_done || pred ())
        {
          break;
        }
      curl_multi_poll (_conn->multi, nullptr, 0, 1000, nullptr);
    }
}

void
transfer::resume ()
{
  if (_paused && !_done)
    {
      _paused = false;
      // May call the callbacks before it returns.
      curl_easy_pause (_conn->easy, CURLPAUSE_CONT);
    }
}

void
transfer::wait_response ()
{
  pump ([this] { return _in.size () > _in_pos || _paused; });
}

bool
transfer::send (std::string_view data)
{
  if (_done || data.empty ())
    {
      return !_done;
    }
  _pending = data;
  resume ();
  pump ([this] { return _pending.empty (); });
  const bool taken = _pending.empty ();
  _pending = {};
  return taken && !(_done && _result != CURLE_OK);
}

std::size_t
transfer::read (char *buffer, std::size_t size)
{
  for (;;)
    {
      const std::size_t avail = _in.size () - _in_pos;
      if (avail > 0)
        {
          const std::size_t n = std::min (avail, size);
          std::memcpy (buffer, _in.data () + _in_pos, n);
          _in_pos += n;
          if (_in_pos == _in.size ())
            {
              _in.clear ();
              _in_pos = 0;
            }
          return n;
        }
      if (_done)
        {
          return 0;
        }
      resume ();
      pump ([this] { return _in.size () > _in_pos || _paused; });
    }
}

void
transfer::finish ()
{
  _eof = true;
  if (_in_mode == in_mode::stream)
    {
      _in_mode = in_mode::drop; // Whatever is left is not read.
    }
  resume ();
  pump ([] { return false; });
}

std::string
transfer::error () const
{
  if (_too_big)
    {
      return "response too large";
    }
  if (_error[0] != '\0')
    {
      return _error;
    }
  return curl_easy_strerror (_result);
}

std::int64_t
transfer::mtime () const
{
  curl_off_t t = -1;
  if (_conn != nullptr)
    {
      curl_easy_getinfo (_conn->easy, CURLINFO_FILETIME_T, &t);
    }
  return static_cast<std::int64_t> (t);
}

std::size_t
transfer::on_header (char *data, std::size_t size, std::size_t n, void *self)
{
  auto *t = static_cast<transfer *> (self);
  const std::string_view line (data, size * n);
  if (line.starts_with ("HTTP/"))
    {
      // A new response (after 1xx, or an authentication round).
      const auto space = line.find (' ');
      long code = 0;
      if (space != std::string_view::npos && line.size () >= space + 4)
        {
          std::from_chars (line.data () + space + 1, line.data () + space + 4,
                           code);
        }
      t->_status = code;
      t->_length.reset ();
    }
  else if (starts_with_nocase (line, "content-length:"))
    {
      std::string_view v = line.substr (15);
      while (!v.empty () && (v.front () == ' ' || v.front () == '\t'))
        {
          v.remove_prefix (1);
        }
      std::uint64_t len = 0;
      const auto r = std::from_chars (v.data (), v.data () + v.size (), len);
      if (r.ec == std::errc ())
        {
          t->_length = len;
        }
    }
  return size * n;
}

std::size_t
transfer::on_write (char *data, std::size_t size, std::size_t n, void *self)
{
  auto *t = static_cast<transfer *> (self);
  const std::size_t total = size * n;
  if (!t->success_status ())
    {
      return total; // Error pages are dropped.
    }
  switch (t->_in_mode)
    {
    case in_mode::drop:
      return total;
    case in_mode::collect:
      if (t->_in.size () + total > t->_in_max)
        {
          t->_too_big = true;
          return 0;
        }
      t->_in.append (data, total);
      return total;
    case in_mode::sink:
      if (!t->_sink (std::string_view (data, total)))
        {
          t->_stopped = true;
          return 0;
        }
      return total;
    case in_mode::stream:
      if (t->_in.size () - t->_in_pos >= t->_in_max)
        {
          t->_paused = true;
          return CURL_WRITEFUNC_PAUSE;
        }
      if (t->_in_pos > 0)
        {
          t->_in.erase (0, t->_in_pos);
          t->_in_pos = 0;
        }
      t->_in.append (data, total);
      return total;
    }
  return total;
}

std::size_t
transfer::on_read (char *data, std::size_t size, std::size_t n, void *self)
{
  auto *t = static_cast<transfer *> (self);
  const std::size_t room = size * n;
  std::size_t got = 0;
  switch (t->_out)
    {
    case out_mode::none:
      return 0;
    case out_mode::memory:
      got = std::min (room, t->_out_data.size () - t->_out_pos);
      std::memcpy (data, t->_out_data.data () + t->_out_pos, got);
      t->_out_pos += got;
      break;
    case out_mode::file:
      got = std::fread (data, 1, room, t->_out_file);
      if (std::ferror (t->_out_file) || (got == 0 && t->_sent < t->_out_size))
        {
          return CURL_READFUNC_ABORT;
        }
      break;
    case out_mode::stream:
      if (t->_pending.empty ())
        {
          if (t->_eof)
            {
              return 0;
            }
          t->_paused = true;
          return CURL_READFUNC_PAUSE;
        }
      got = std::min (room, t->_pending.size ());
      std::memcpy (data, t->_pending.data (), got);
      t->_pending.remove_prefix (got);
      break;
    }
  t->_sent += got;
  return got;
}

int
transfer::on_seek (void *self, curl_off_t offset, int origin)
{
  auto *t = static_cast<transfer *> (self);
  if (origin != SEEK_SET || offset < 0)
    {
      return CURL_SEEKFUNC_CANTSEEK;
    }
  const auto pos = static_cast<std::uint64_t> (offset);
  switch (t->_out)
    {
    case out_mode::memory:
      if (pos > t->_out_data.size ())
        {
          return CURL_SEEKFUNC_FAIL;
        }
      t->_out_pos = static_cast<std::size_t> (pos);
      t->_sent = pos;
      return CURL_SEEKFUNC_OK;
    case out_mode::file:
#ifdef _WIN32
      if (_fseeki64 (t->_out_file, offset, SEEK_SET) != 0)
#else
      if (::fseeko (t->_out_file, static_cast<off_t> (offset), SEEK_SET) != 0)
#endif
        {
          return CURL_SEEKFUNC_FAIL;
        }
      t->_sent = pos;
      return CURL_SEEKFUNC_OK;
    default:
      return CURL_SEEKFUNC_CANTSEEK;
    }
}

} // namespace lbdav
