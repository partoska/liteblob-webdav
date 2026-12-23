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

// The WebDAV backend for LiteBlob, loaded as plugin "webdav".
//
// Layout under <url>, for depth 0 (the default; 1 and 2 shard like fs):
//
//   <store>/.liteblob              layout file: [layout] format, depth
//   <store>/<uuid>.<version>       body
//   <meta>/<uuid>.ini              metadata
//   <meta>/.tmp/                   metadata being uploaded
//   <store>/.tmp/                  files that try the server out
//
// A body never changes and nobody looks at it before metadata names it
// (see <liteblob/plugin.h>), so it is uploaded under its own name at once.
// Bodies stream to the server as they arrive (chunked); the size the server
// stored is checked before the metadata is written. For servers that do not
// take chunked uploads, upload=spool collects a body first (in memory, then
// in a local temporary file) and sends it with its length.
//
// Metadata is what publishes a write. It is uploaded to a temporary file
// and MOVEd into place, so nobody sees a half-written one; MOVE without
// overwriting makes creation exclusive. There is no conditional replace, so
// only one LiteBlob may write to a store at a time.
//
// Servers differ where they should not, so opening a store tries two things
// out in <store>/.tmp/ (once per store and process): whether a chunked
// upload arrives intact (upload=auto picks stream or spool by it), and
// whether MOVE with "Overwrite: T" replaces the target. Some servers answer
// 204 and keep the old file (saving the new one as "name (1)"); there
// metadata is replaced with one PUT onto the file itself.

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <liteblob/plugin.hpp>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "dav.hpp"
#include "http.hpp"

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 * Definitions
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

namespace
{

namespace fs = std::filesystem;
namespace sdk = liteblob::sdk;
using sdk::status;

// Bodies up to this size are spooled in memory, larger ones in a file.
constexpr std::size_t SPOOL_MEMORY = 1024 * 1024;
// Read buffer of a download.
constexpr std::size_t READ_BUFFER = 256 * 1024;
// Largest metadata blob read.
constexpr std::size_t MAX_META = 1024 * 1024;
// Temporary files older than this are left over from crashes.
constexpr auto STALE_TEMP = std::chrono::hours (24);

constexpr const char *LAYOUT_FILE = ".liteblob";
constexpr const char *STORE_ID_FILE = ".store-id";
constexpr const char *TEMP_DIR = ".tmp/";

const std::string PROPFIND_FILE
    = "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
      "<d:propfind xmlns:d=\"DAV:\"><d:prop><d:resourcetype/>"
      "<d:getcontentlength/><d:getlastmodified/></d:prop></d:propfind>";

const std::set<std::string, std::less<>> OPTIONS
    = { "url",    "username",  "password", "auth",    "depth",
        "upload", "spool_dir", "ca_file",  "timeout", "retries" };

std::string
env (const char *name)
{
  const char *value = std::getenv (name);
  return value != nullptr ? value : "";
}

// 16 random hex digits for temporary names.
std::string
random_suffix ()
{
  thread_local std::mt19937_64 rng (
      std::random_device{}()
      ^ std::hash<std::thread::id>{}(std::this_thread::get_id ()));
  static constexpr char HEX[] = "0123456789abcdef";
  std::uint64_t v = rng ();
  std::string out (16, '0');
  for (char &c : out)
    {
      c = HEX[v & 0x0f];
      v >>= 4;
    }
  return out;
}

bool
is_2xx (long code)
{
  return code >= 200 && code < 300;
}

// Checks the server URL and returns it without trailing slashes.
std::string
check_url (std::string url)
{
  while (!url.empty () && url.back () == '/')
    {
      url.pop_back ();
    }
  std::string lower = url.substr (0, 8);
  std::transform (lower.begin (), lower.end (), lower.begin (),
                  [] (unsigned char c)
                    { return static_cast<char> (std::tolower (c)); });
  const std::size_t start = lower.starts_with ("https://")  ? 8
                            : lower.starts_with ("http://") ? 7
                                                            : 0;
  const std::size_t host_end = url.find ('/', start);
  const std::string authority = url.substr (start, host_end - start);
  if (start == 0 || authority.empty ()
      || authority.find ('@') != std::string::npos
      || url.find_first_of ("?# ") != std::string::npos)
    {
      throw std::runtime_error (
          "url must be an http:// or https:// address without credentials, "
          "query or fragment (set username and password apart)");
    }
  return url;
}

class webdav_backend;

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 * Definitions - writer
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class webdav_writer : public sdk::writer
{
public:
  webdav_writer (webdav_backend &b, std::string url)
      : _b (b), _url (std::move (url))
  {
  }
  ~webdav_writer () override;

  // Begins the chunked upload (upload=stream).
  status begin_stream ();

  status write (sdk::bytes data) override;
  status commit () override;

private:
  status spool (sdk::bytes data);
  status upload_spooled ();

  webdav_backend &_b;
  std::string _url;
  bool _uploading = false; // There may be something at _url.
  bool _committed = false;

  // upload=spool
  std::string _memory;
  lbdav::spool_file _file;
  std::uint64_t _size = 0;

  // upload=stream
  std::unique_ptr<lbdav::transfer> _put;
};

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 * Definitions - reader
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class webdav_reader : public sdk::reader
{
public:
  webdav_reader (webdav_backend &b, std::string url,
                 std::unique_ptr<lbdav::transfer> t, std::uint64_t skip)
      : _b (b), _url (std::move (url)), _t (std::move (t)), _skip (skip)
  {
  }

  status read (sdk::mutable_bytes buffer, std::size_t &size) override;

private:
  webdav_backend &_b;
  std::string _url;
  std::unique_ptr<lbdav::transfer> _t; // Null for an empty range.
  std::uint64_t _skip; // Bytes still to drop (the server ignored Range).
};

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 * Definitions - backend
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class webdav_backend : public sdk::backend
{
public:
  webdav_backend (const sdk::host &host, const sdk::config &cfg)
      : _host (host), _http (make_client_options (host, cfg))
  {
    _url = check_url (cfg.option ("url", env ("WEBDAV_URL")));
    const std::string store = cfg.store.empty () ? "store" : cfg.store;
    const std::string meta = cfg.meta.empty () ? "meta" : cfg.meta;
    if (!lbdav::valid_relative_path (store)
        || !lbdav::valid_relative_path (meta))
      {
        throw std::runtime_error (
            "store and meta must be relative paths under url");
      }
    _store_url = join (store);
    _meta_url = join (meta);
    if (_store_url == _meta_url)
      {
        throw std::runtime_error ("store and meta must differ");
      }

    const std::string upload = cfg.option ("upload", "auto");
    if (upload != "auto" && upload != "spool" && upload != "stream")
      {
        throw std::runtime_error ("upload must be auto, stream or spool");
      }
    _spool_dir = cfg.option ("spool_dir", "");
    if (_spool_dir.empty ())
      {
        _spool_dir = fs::temp_directory_path ();
      }

    std::optional<int> depth;
    if (auto it = cfg.options.find ("depth"); it != cfg.options.end ())
      {
        if (it->second != "0" && it->second != "1" && it->second != "2")
          {
            throw std::runtime_error ("depth must be 0, 1 or 2");
          }
        depth = it->second[0] - '0';
      }

    const bool read_only = cfg.mode == LB_OPEN_READ;
    for (const std::string &root : { _store_url, _meta_url })
      {
        std::optional<std::uint64_t> unused;
        if (read_only && propfind_one (root, unused, false) != status::ok)
          {
            throw std::runtime_error ("there is no store to read: cannot "
                                      "open "
                                      + root);
          }
      }
    if (read_only)
      {
        // Only looking: nothing is made, probed or cleaned up.
        const lbdav::layout l = load_layout (depth, true);
        _depth = l.depth;
        _plain = l.plain;
        _host.info ("store " + _store_url + ", meta " + _meta_url + ", depth "
                    + std::to_string (_depth) + ", read-only");
        return;
      }

    make_collection (_url, store);
    make_collection (_url, meta);
    for (const std::string &root : { _store_url, _meta_url })
      {
        if (!ensure_dir (root + TEMP_DIR))
          {
            throw std::runtime_error ("cannot create " + root + TEMP_DIR);
          }
      }
    const lbdav::layout l = load_layout (depth, false);
    _depth = l.depth;
    _plain = l.plain;
    remove_stale_temps (_store_url + TEMP_DIR);
    remove_stale_temps (_meta_url + TEMP_DIR);
    const traits t = server_traits (upload == "auto");
    _stream = upload == "stream" || (upload == "auto" && t.chunked);
    _move_replaces = t.move_replaces;
    _host.info ("store " + _store_url + ", meta " + _meta_url + ", depth "
                + std::to_string (_depth) + ", upload "
                + (_stream ? "stream" : "spool"));
    if (upload == "auto" && !t.chunked)
      {
        _host.info (
            "the server does not take chunked uploads; bodies are spooled");
      }
    if (!_move_replaces)
      {
        _host.warn (
            "the server does not replace files on MOVE; metadata is written "
            "in place instead");
      }
  }

  status
  open_writer (std::string_view id, std::string_view version,
               std::unique_ptr<sdk::writer> &out) override
  {
    if (!sdk::is_body (id, version))
      {
        return status::invalid;
      }
    const std::string url = body_url (id, version);
    if (!ensure_dir (dir_of (url)))
      {
        return status::io;
      }
    auto w = std::make_unique<webdav_writer> (*this, url);
    if (_stream)
      {
        if (const status s = w->begin_stream (); s != status::ok)
          {
            return s;
          }
      }
    out = std::move (w);
    return status::ok;
  }

  status
  open_reader (std::string_view id, std::string_view version,
               std::uint64_t offset,
               std::unique_ptr<sdk::reader> &out) override
  {
    if (!sdk::is_body (id, version))
      {
        return status::invalid;
      }
    const std::string url = body_url (id, version);
    std::unique_ptr<lbdav::transfer> t;
    for (int attempt = 0;; ++attempt)
      {
        t = std::make_unique<lbdav::transfer> (_http, "GET", url);
        if (offset > 0)
          {
            t->header ("Range: bytes=" + std::to_string (offset) + "-");
          }
        t->stream (READ_BUFFER);
        if (!t->start ())
          {
            return fail ("GET", url, t->error ());
          }
        // The response is open before this returns, so a removal that
        // comes later does not change what this reader reads.
        t->wait_response ();
        const long code = t->ok () ? t->status () : 0;
        if (!t->done () || attempt >= _http.retries ()
            || !lbdav::retryable ("GET", code, t->code ()))
          {
            break;
          }
        _host.warn (
            "retrying GET " + url + " after "
            + (code != 0 ? "HTTP " + std::to_string (code) : t->error ()));
        std::this_thread::sleep_for (std::chrono::milliseconds (250)
                                     * (1 << (2 * attempt)));
      }
    if (t->done () && !t->ok ())
      {
        return fail ("GET", url, t->error ());
      }
    switch (t->status ())
      {
      case 200:
        out = std::make_unique<webdav_reader> (*this, url, std::move (t),
                                               offset);
        return status::ok;
      case 206:
        out = std::make_unique<webdav_reader> (*this, url, std::move (t), 0);
        return status::ok;
      case 416: // At or past the end.
        out = std::make_unique<webdav_reader> (*this, url, nullptr, 0);
        return status::ok;
      case 404:
        return status::not_found;
      default:
        return fail ("GET", url, t->status ());
      }
  }

  status
  stat (std::string_view id, std::string_view version,
        sdk::stat_info &out) override
  {
    return sdk::is_body (id, version)
               ? remote_stat (body_url (id, version), out)
               : status::invalid;
  }

  status
  remove_body (std::string_view id, std::string_view version) override
  {
    return sdk::is_body (id, version) ? remove_file (body_url (id, version))
                                      : status::invalid;
  }

  // There is no conditional replace that every server has, so there is no
  // revision, and only one liteblob server may write to a store.
  bool
  single_writer () const override
  {
    return true;
  }

  status
  read_meta (std::string_view id, std::string &meta,
             std::string &revision) override
  {
    if (!lbdav::is_uuid (id))
      {
        return status::invalid;
      }
    revision.clear ();
    const std::string url = meta_url (id);
    auto r = _http.request ("GET", url, {}, nullptr, MAX_META);
    if (r.status == 200)
      {
        meta = std::move (r.body);
        return status::ok;
      }
    return r.status == 404 ? status::not_found : fail ("GET", url, r);
  }

  status
  put_meta (std::string_view id, sdk::bytes meta, lb_put_mode mode,
            std::string_view) override
  {
    if (!lbdav::is_uuid (id))
      {
        return status::invalid;
      }
    const std::string target = meta_url (id);
    if (!ensure_dir (dir_of (target)))
      {
        return status::io;
      }
    const std::string data (reinterpret_cast<const char *> (meta.data ()),
                            meta.size ());
    return put_file (target,
                     _meta_url + TEMP_DIR + std::string (id) + "."
                         + random_suffix () + ".ini",
                     data, mode);
  }

  status
  read_store_id (lb_root root, std::string &id) override
  {
    const std::string url = root_url (root) + STORE_ID_FILE;
    auto r = _http.request ("GET", url, {}, nullptr, 1024);
    if (r.status != 200)
      {
        return r.status == 404 ? status::not_found : fail ("GET", url, r);
      }
    id = r.body.substr (0, r.body.find_first_of ("\r\n"));
    return status::ok;
  }

  status
  write_store_id (lb_root root, std::string_view id, lb_put_mode mode) override
  {
    const std::string url = root_url (root);
    return put_file (url + STORE_ID_FILE,
                     url + TEMP_DIR + "store-id." + random_suffix (),
                     std::string (id) + "\n", mode);
  }

  // Stores a small file under target in one step, by way of tmp.
  status
  put_file (const std::string &target, const std::string &tmp,
            const std::string &data, lb_put_mode mode)
  {
    const std::vector<std::string> type = { "Content-Type: text/plain" };
    const bool create = mode == LB_PUT_CREATE;
    if (!create && !_move_replaces)
      {
        auto r = _http.request ("PUT", target, type, &data, MAX_META,
                                lbdav::retry_mode::publish);
        if (is_2xx (r.status))
          {
            return status::ok;
          }
        fail ("PUT", target, r);
        return r.status == 0 || r.status >= 500 ? status::uncertain
                                                : status::io;
      }

    auto r = _http.request ("PUT", tmp, type, &data);
    if (!is_2xx (r.status))
      {
        fail ("PUT", tmp, r);
        drop (tmp);
        return status::io;
      }
    r = _http.request ("MOVE", tmp,
                       { "Destination: " + target,
                         std::string ("Overwrite: ") + (create ? "F" : "T") });
    if (r.status == 201 || r.status == 204)
      {
        return status::ok;
      }
    if (r.status != 412)
      {
        fail ("MOVE", target, r);
      }
    drop (tmp);
    if (r.status == 412)
      {
        return create ? status::exists : status::io;
      }
    // Without a clear answer the file may have moved; so it may have when a
    // repeated request does not find it any more.
    return r.status == 0 || r.status == 404 || r.status >= 500
               ? status::uncertain
               : status::io;
  }

  status
  remove_meta (std::string_view id, std::string_view) override
  {
    return lbdav::is_uuid (id) ? remove_file (meta_url (id)) : status::invalid;
  }

  status
  list (const std::function<bool (std::string_view)> &fn) override
  {
    bool go_on = true;
    std::set<std::string, std::less<>> seen;
    status s = list_tree (
        _meta_url,
        [&] (const std::string &name, const lbdav::entry &)
          {
            const std::string_view id = std::string_view (name).substr (0, 36);
            if (name.size () != 40 || !name.ends_with (".ini")
                || !lbdav::is_uuid (id))
              {
                return true;
              }
            if (_plain)
              {
                seen.emplace (id);
              }
            return fn (id);
          },
        go_on);
    if (s != status::ok || !go_on || !_plain)
      {
        return s;
      }
    // Plain bodies without metadata are objects as well.
    return list_tree (
        _store_url,
        [&] (const std::string &name, const lbdav::entry &)
          {
            return !lbdav::is_uuid (name) || seen.contains (name) || fn (name);
          },
        go_on);
  }

  status
  list_bodies (const body_fn &fn) override
  {
    bool go_on = true;
    // Bodies are judged by their metadata: a file of it that lies where no
    // lookup finds it would condemn the body it names.
    if (const status s = list_tree (
            _meta_url, [] (const std::string &, const lbdav::entry &)
              { return true; }, go_on);
        s != status::ok)
      {
        return s;
      }
    return list_tree (
        _store_url,
        [&] (const std::string &name, const lbdav::entry &e)
          {
            std::string_view id, version;
            if (!sdk::parse_body_name (name, id, version))
              {
                return true;
              }
            // Without a date it is as young as can be: nobody sweeps it.
            const time_t t
                = e.last_modified.empty ()
                      ? -1
                      : curl_getdate (e.last_modified.c_str (), nullptr);
            return fn (id, version,
                       t > 0 ? static_cast<std::int64_t> (t) * 1000
                             : INT64_MAX);
          },
        go_on);
  }

  // For the writer.
  lbdav::client &
  http ()
  {
    return _http;
  }
  const sdk::host &
  host () const
  {
    return _host;
  }
  const fs::path &
  spool_dir () const
  {
    return _spool_dir;
  }

  // Size and time of a stored file: HEAD, or PROPFIND when HEAD has no
  // length, as some servers do for empty files.
  status
  remote_stat (const std::string &url, sdk::stat_info &out)
  {
    auto r = _http.request ("HEAD", url);
    if (r.status == 404)
      {
        return status::not_found;
      }
    if (r.status != 200)
      {
        return fail ("HEAD", url, r);
      }
    out.mtime_ms = r.mtime > 0 ? r.mtime * 1000 : 0;
    if (r.length)
      {
        out.size = *r.length;
        return status::ok;
      }
    std::optional<std::uint64_t> length;
    if (const status s = propfind_one (url, length); s != status::ok)
      {
        return s;
      }
    out.size = length.value_or (LB_SIZE_UNKNOWN);
    return status::ok;
  }

  status
  remote_size (const std::string &url, std::uint64_t &size)
  {
    sdk::stat_info info;
    const status s = remote_stat (url, info);
    size = info.size == LB_SIZE_UNKNOWN ? 0 : info.size;
    return s;
  }

  status
  fail (const char *method, const std::string &url,
        const std::string &error) const
  {
    _host.error (std::string (method) + " " + url + ": " + error);
    return status::io;
  }

  status
  fail (const char *method, const std::string &url, long code) const
  {
    return fail (method, url, "HTTP " + std::to_string (code));
  }

  status
  fail (const char *method, const std::string &url,
        const lbdav::client::reply &r) const
  {
    return fail (method, url, describe (r));
  }

  static std::string
  describe (const lbdav::client::reply &r)
  {
    return r.status != 0 ? "HTTP " + std::to_string (r.status) : r.error;
  }

  void
  drop (const std::string &url)
  {
    auto r = _http.request ("DELETE", url);
    if (!is_2xx (r.status) && r.status != 404)
      {
        _host.warn ("cannot delete " + url + ": " + describe (r));
      }
  }

private:
  static lbdav::client_options
  make_client_options (const sdk::host &host, const sdk::config &cfg)
  {
    for (const auto &[key, value] : cfg.options)
      {
        if (!OPTIONS.contains (key))
          {
            throw std::runtime_error (
                "unknown option '" + key
                + "' (known: url, username, password, auth, depth, upload, "
                  "spool_dir, ca_file, timeout, retries)");
          }
      }
    lbdav::client_options o;
    o.username = cfg.option ("username", env ("WEBDAV_USERNAME"));
    o.password = cfg.option ("password", env ("WEBDAV_PASSWORD"));
    o.auth = cfg.option ("auth", "basic");
    if (o.auth != "basic" && o.auth != "digest" && o.auth != "any")
      {
        throw std::runtime_error ("auth must be basic, digest or any");
      }
    if (o.username.empty () && !o.password.empty ())
      {
        throw std::runtime_error ("a password needs a username");
      }
    o.ca_file = cfg.option ("ca_file", "");
    const std::string timeout = cfg.option ("timeout", "10");
    char *end = nullptr;
    const long seconds = std::strtol (timeout.c_str (), &end, 10);
    if (end == timeout.c_str () || *end != '\0' || seconds < 1
        || seconds > 3600)
      {
        throw std::runtime_error ("timeout must be 1 to 3600 seconds");
      }
    o.connect_timeout_ms = seconds * 1000;
    const std::string retries = cfg.option ("retries", "3");
    if (retries.size () != 1 || retries[0] < '0' || retries[0] > '6')
      {
        throw std::runtime_error ("retries must be 0 to 6");
      }
    o.retries = retries[0] - '0';
    o.on_retry
        = [host] (const std::string &what) { host.warn ("retrying " + what); };
    return o;
  }

  std::string
  join (const std::string &path) const
  {
    std::string url = _url + "/" + lbdav::encode_path (path);
    if (url.back () != '/')
      {
        url += '/';
      }
    return url;
  }

  static std::string
  dir_of (const std::string &url)
  {
    return url.substr (0, url.rfind ('/') + 1);
  }

  std::string
  body_url (std::string_view id, std::string_view version) const
  {
    return _store_url + lbdav::shard (id, _depth)
           + sdk::body_name (id, version);
  }

  std::string
  meta_url (std::string_view id) const
  {
    return _meta_url + lbdav::shard (id, _depth) + std::string (id) + ".ini";
  }

  status
  remove_file (const std::string &url)
  {
    auto r = _http.request ("DELETE", url);
    return r.status == 404     ? status::not_found
           : is_2xx (r.status) ? status::ok
                               : fail ("DELETE", url, r);
  }

  // What the server does with chunked uploads and with MOVE onto a file.
  struct traits
  {
    bool tested_chunked = false;
    bool chunked = false;
    bool move_replaces = true;
  };

  // A server can reject the upload outright, or accept it and store
  // the wrong number of bytes. In both cases try a known length next.
  bool
  try_chunked (const std::string &url, const std::string &content)
  {
    lbdav::transfer put (_http, "PUT", url);
    put.body_stream ();
    if (put.start () && put.send (content))
      {
        put.finish ();
      }
    if (put.status () == 400 || put.status () == 411 || put.status () == 501)
      {
        return false;
      }
    if (!put.ok () || !is_2xx (put.status ()))
      {
        throw std::runtime_error (
            "cannot write " + url + ": "
            + (put.ok () ? "HTTP " + std::to_string (put.status ())
                         : put.error ()));
      }
    std::uint64_t size = 0;
    if (remote_size (url, size) != status::ok)
      {
        throw std::runtime_error ("cannot read the size of " + url);
      }
    return size == content.size ();
  }

  // Tries the server out once per store URL and process: uploads a small
  // file, then (chunked when asked) a second one, checks the size it
  // stored, and moves it onto the first.
  traits
  server_traits (bool test_chunked)
  {
    static std::mutex mutex;
    static std::map<std::string, traits> known;
    {
      std::lock_guard<std::mutex> guard (mutex);
      if (auto it = known.find (_store_url);
          it != known.end () && (!test_chunked || it->second.tested_chunked))
        {
          return it->second;
        }
    }
    traits t;
    const std::string dir = _store_url + TEMP_DIR;
    // Named like an upload, so a crash leaves nothing that stays.
    const std::string prefix
        = "00000000-0000-0000-0000-000000000000." + random_suffix ();
    const std::string a = dir + prefix + ".a";
    const std::string b = dir + prefix + ".b";
    const std::string one = "1";
    auto r = _http.request ("PUT", a, {}, &one);
    if (!is_2xx (r.status))
      {
        throw std::runtime_error ("cannot write " + a + ": " + describe (r));
      }
    const std::string content = "liteblob";
    try
      {
        t.tested_chunked = test_chunked;
        t.chunked = test_chunked && try_chunked (b, content);
        if (!t.chunked)
          {
            r = _http.request ("PUT", b, {}, &content);
            if (!is_2xx (r.status))
              {
                throw std::runtime_error ("cannot write " + b + ": "
                                          + describe (r));
              }
            std::uint64_t size = 0;
            if (remote_size (b, size) != status::ok || size != content.size ())
              {
                throw std::runtime_error ("cannot verify an upload with "
                                          "Content-Length to "
                                          + b);
              }
          }
        r = _http.request ("MOVE", b, { "Destination: " + a, "Overwrite: T" });
        std::uint64_t a_size = 0;
        if ((r.status != 201 && r.status != 204)
            || remote_size (a, a_size) != status::ok)
          {
            throw std::runtime_error ("cannot move " + b + " onto " + a + ": "
                                      + describe (r));
          }
        t.move_replaces = a_size == content.size ();
      }
    catch (...)
      {
        drop (b);
        drop (a);
        throw;
      }
    drop (a);
    if (!t.move_replaces)
      {
        // Whatever the server made of the second file ("x (1)").
        bool stopped = false;
        std::vector<std::string> leftovers;
        (void)propfind_children (
            dir,
            [&] (const std::string &name, const lbdav::entry &)
              {
                if (name.starts_with (prefix))
                  {
                    leftovers.push_back (dir + lbdav::encode_path (name));
                  }
                return true;
              },
            stopped);
        for (const auto &u : leftovers)
          {
            drop (u);
          }
      }
    std::lock_guard<std::mutex> guard (mutex);
    if (test_chunked || !known.contains (_store_url))
      {
        known[_store_url] = t;
      }
    return t;
  }

  // Makes a collection exists; MKCOL answers 405 when it does already.
  bool
  ensure_dir (const std::string &url)
  {
    if (url == _store_url || url == _meta_url)
      {
        return true;
      }
    {
      std::lock_guard<std::mutex> guard (_dirs_mutex);
      if (_dirs.contains (url))
        {
          return true;
        }
    }
    // Shard folders of depth 2 need their parent first.
    const std::string parent = dir_of (url.substr (0, url.size () - 1));
    if ((parent.size () > _store_url.size ()
         && parent.starts_with (_store_url))
        || (parent.size () > _meta_url.size ()
            && parent.starts_with (_meta_url)))
      {
        if (!ensure_dir (parent))
          {
            return false;
          }
      }
    // A folder made a moment ago may not be visible yet, and some servers
    // refuse MKCOL on an existing folder with 403; so look, and try again.
    for (int attempt = 0;; ++attempt)
      {
        auto r = _http.request ("MKCOL", url);
        std::optional<std::uint64_t> unused;
        if (r.status == 201 || r.status == 405
            || (r.status != 0
                && propfind_one (url, unused, false) == status::ok))
          {
            break;
          }
        if (attempt == 3)
          {
            fail ("MKCOL", url, r);
            return false;
          }
        std::this_thread::sleep_for (std::chrono::milliseconds (250)
                                     * (1 << (2 * attempt)));
      }
    std::lock_guard<std::mutex> guard (_dirs_mutex);
    _dirs.insert (url);
    return true;
  }

  // Creates base/path and its parents when they are missing.
  void
  make_collection (const std::string &base, const std::string &path)
  {
    const std::string url = join (path);
    std::optional<std::uint64_t> unused;
    if (propfind_one (url, unused, false) == status::ok)
      {
        return;
      }
    if (propfind_one (base + "/", unused, false) == status::not_found)
      {
        throw std::runtime_error ("WebDAV base folder " + base
                                  + " does not exist. Set url to an existing "
                                    "collection and use store and meta for "
                                    "new folders under it.");
      }
    std::string current = base + "/";
    std::size_t start = 0;
    while (start < path.size ())
      {
        auto end = path.find ('/', start);
        if (end == std::string::npos)
          {
            end = path.size ();
          }
        current += lbdav::encode_path (path.substr (start, end - start)) + "/";
        start = end + 1;
        auto r = _http.request ("MKCOL", current);
        if (r.status != 201 && r.status != 405
            && propfind_one (current, unused, false) != status::ok)
          {
            throw std::runtime_error ("cannot create " + current + ": "
                                      + describe (r));
          }
      }
  }

  // PROPFIND with Depth 0: ok when the resource exists.
  status
  propfind_one (const std::string &url, std::optional<std::uint64_t> &length,
                bool log = true)
  {
    lbdav::transfer t (_http, "PROPFIND", url);
    t.header ("Depth: 0");
    t.header ("Content-Type: application/xml; charset=utf-8");
    t.body (PROPFIND_FILE);
    bool found = false;
    lbdav::multistatus_parser parser (
        [&] (const lbdav::entry &e)
          {
            found = true;
            length = e.length;
            return true;
          });
    t.sink ([&] (std::string_view data) { return parser.feed (data); });
    if (!t.start ())
      {
        return log ? fail ("PROPFIND", url, t.error ()) : status::io;
      }
    t.finish ();
    if (t.ok () && t.status () == 404)
      {
        return status::not_found;
      }
    if (!t.ok () || t.status () != 207 || !parser.complete () || !found)
      {
        if (log)
          {
            fail ("PROPFIND", url,
                  t.ok () ? "HTTP " + std::to_string (t.status ())
                          : t.error ());
          }
        return status::io;
      }
    return status::ok;
  }

  // Lists the entries of a collection: fn gets the name and the entry.
  status
  propfind_children (const std::string &url,
                     const std::function<bool (const std::string &,
                                               const lbdav::entry &)> &fn,
                     bool &stopped)
  {
    lbdav::transfer t (_http, "PROPFIND", url);
    t.header ("Depth: 1");
    t.header ("Content-Type: application/xml; charset=utf-8");
    t.body (PROPFIND_FILE);
    const std::string self = lbdav::href_path (url);
    bool invalid = false;
    lbdav::multistatus_parser parser (
        [&] (const lbdav::entry &e)
          {
            const std::string path = lbdav::href_path (e.href);
            if (path == self)
              {
                invalid = !e.collection;
                return !invalid;
              }
            const auto slash = path.rfind ('/');
            if (path.empty () || slash == std::string::npos
                || std::string_view (path).substr (0, slash) != self)
              {
                invalid = true;
                return false;
              }
            return fn (lbdav::last_segment (path), e);
          });
    t.sink ([&] (std::string_view data) { return parser.feed (data); });
    if (!t.start ())
      {
        return fail ("PROPFIND", url, t.error ());
      }
    t.finish ();
    if (invalid || (t.stopped () && !parser.stopped ()))
      {
        return fail ("PROPFIND", url,
                     "incomplete listing: expected a valid "
                     "href and readable resourcetype for every entry");
      }
    stopped = parser.stopped ();
    if (stopped)
      {
        return status::ok;
      }
    if (!t.ok ())
      {
        return fail ("PROPFIND", url, t.error ());
      }
    if (t.status () != 207)
      {
        return fail ("PROPFIND", url, t.status ());
      }
    if (!parser.complete ())
      {
        return fail ("PROPFIND", url, "malformed multistatus response");
      }
    return status::ok;
  }

  // Whether a folder that is no part of a store cannot hold objects that
  // somebody has moved: those of the server and hidden ones.
  static bool
  is_foreign_dir (const std::string &name)
  {
    return std::string_view (".@#$").find (name[0]) != std::string_view::npos
           || name == "lost+found" || name == "System Volume Information";
  }

  static bool
  is_object_file (std::string_view name)
  {
    std::string_view id;
    std::string_view version;
    return sdk::parse_body_name (name, id, version)
           || (name.size () == 40 && name.ends_with (".ini")
               && lbdav::is_uuid (name.substr (0, 36)));
  }

  // Calls fn with every object file under root until it returns false,
  // which clears go_on. Folders where no lookup goes are looked into as
  // well: a file there would pass for missing, so it is an error.
  status
  list_tree (const std::string &root,
             const std::function<bool (const std::string &,
                                       const lbdav::entry &)> &fn,
             bool &go_on)
  {
    return list_dir (root, root, fn, go_on);
  }

  status
  list_dir (const std::string &root, const std::string &url,
            const std::function<bool (const std::string &,
                                      const lbdav::entry &)> &fn,
            bool &go_on)
  {
    std::vector<std::string> folders;
    std::string misplaced;
    std::string alien; // Metadata among the bodies, or the other way.
    bool stopped = false;
    const status s = propfind_children (
        url,
        [&] (const std::string &name, const lbdav::entry &e)
          {
            if (e.collection)
              {
                const std::string child
                    = url + lbdav::encode_path (name) + "/";
                if (!is_foreign_dir (name) && child != _store_url
                    && child != _meta_url)
                  {
                    folders.push_back (child);
                  }
              }
            else if (is_object_file (name))
              {
                if (url != root + lbdav::shard (name.substr (0, 36), _depth))
                  {
                    misplaced = name;
                    return false;
                  }
                if (name.ends_with (".ini") != (root == _meta_url))
                  {
                    alien = name;
                    return false;
                  }
                go_on = fn (name, e);
              }
            return go_on;
          },
        stopped);
    if (!misplaced.empty ())
      {
        _host.error (url + misplaced
                     + " does not belong there in a store of depth "
                     + std::to_string (_depth) + ": its place is " + root
                     + lbdav::shard (misplaced.substr (0, 36), _depth));
        return status::io;
      }
    if (!alien.empty ())
      {
        _host.error (url + alien + " does not belong there: its place is "
                     + "under "
                     + (root == _meta_url ? _store_url : _meta_url));
        return status::io;
      }
    if (s != status::ok)
      {
        return s;
      }
    std::sort (folders.begin (), folders.end ());
    for (const auto &folder : folders)
      {
        if (!go_on)
          {
            break;
          }
        if (const status sub = list_dir (root, folder, fn, go_on);
            sub != status::ok)
          {
            return sub;
          }
      }
    return status::ok;
  }

  const std::string &
  root_url (lb_root root) const
  {
    return root == LB_ROOT_STORE ? _store_url : _meta_url;
  }

  // Reads or creates <store>/.liteblob and returns the layout in effect.
  lbdav::layout
  load_layout (std::optional<int> requested, bool read_only)
  {
    const std::string url = _store_url + LAYOUT_FILE;
    auto r = _http.request ("GET", url, {}, nullptr, 64 * 1024);
    if (r.status == 200)
      {
        const std::optional<lbdav::layout> existing
            = lbdav::parse_layout (r.body);
        if (!existing)
          {
            throw std::runtime_error (
                url
                + " has no valid [layout] depth, or is of a "
                  "newer format");
          }
        if (requested && *requested != existing->depth)
          {
            throw std::runtime_error ("the store was created with depth "
                                      + std::to_string (existing->depth)
                                      + "; it cannot change to "
                                      + std::to_string (*requested));
          }
        return *existing;
      }
    if (r.status != 404)
      {
        throw std::runtime_error ("cannot read " + url + ": " + describe (r));
      }
    // A store with an id had a layout file; a guess would hide objects.
    std::string id;
    const status marked = read_store_id (LB_ROOT_STORE, id);
    if (marked != status::not_found)
      {
        throw std::runtime_error (
            marked == status::ok
                ? "the layout file " + url
                      + " is missing, so objects may be anywhere; restore it "
                        "([layout], format=1, depth=N)"
                : "cannot read the store id in " + _store_url);
      }
    // Whatever is there came before the layout file.
    lbdav::layout l{ requested.value_or (0), false };
    bool flat = false;
    bool sharded = false;
    bool stopped = false;
    const status s = propfind_children (
        _store_url,
        [&] (const std::string &name, const lbdav::entry &e)
          {
            flat = !e.collection && lbdav::is_uuid (name);
            sharded = sharded || (e.collection && lbdav::is_shard_name (name));
            l.plain = l.plain || flat || sharded;
            return !flat;
          },
        stopped);
    if (s != status::ok)
      {
        throw std::runtime_error ("cannot list " + _store_url);
      }
    if (sharded && !requested)
      {
        throw std::runtime_error ("the store holds shard folders, but its "
                                  "layout file "
                                  + url
                                  + " is missing; use depth=1 or depth=2, "
                                    "as it was created");
      }
    if (flat && l.depth > 0)
      {
        // Objects stored without shard folders would disappear.
        throw std::runtime_error (
            "the store holds objects without shard folders; use depth=0");
      }
    if (read_only)
      {
        l.plain = true;
        return l;
      }
    const std::string text = lbdav::layout_text (l);
    r = _http.request ("PUT", url, { "Content-Type: text/plain" }, &text);
    if (!is_2xx (r.status))
      {
        throw std::runtime_error ("cannot write " + url + ": " + describe (r));
      }
    return l;
  }

  // Deletes temporary files left over by crashes.
  void
  remove_stale_temps (const std::string &url)
  {
    const auto now = std::chrono::system_clock::now ();
    std::vector<std::string> stale;
    bool stopped = false;
    (void)propfind_children (
        url,
        [&] (const std::string &name, const lbdav::entry &e)
          {
            if (e.collection || e.last_modified.empty ()
                || !lbdav::is_temp_name (name))
              {
                return true;
              }
            const time_t t = curl_getdate (e.last_modified.c_str (), nullptr);
            if (t > 0
                && now - std::chrono::system_clock::from_time_t (t)
                       > STALE_TEMP)
              {
                stale.push_back (url + lbdav::encode_path (name));
              }
            return true;
          },
        stopped);
    for (const auto &u : stale)
      {
        drop (u);
      }
  }

  sdk::host _host;
  lbdav::client _http;
  std::string _url;
  std::string _store_url; // Both end with a slash.
  std::string _meta_url;
  int _depth = 0;
  bool _plain = true;
  bool _stream = false;
  bool _move_replaces = true;
  fs::path _spool_dir;
  std::mutex _dirs_mutex;
  std::set<std::string> _dirs; // Collections known to exist.
};

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 * Definitions - writer and reader
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

webdav_writer::~webdav_writer ()
{
  if (_put)
    {
      _put.reset (); // Aborts the upload.
    }
  if (_uploading && !_committed)
    {
      _b.drop (_url);
    }
}

status
webdav_writer::begin_stream ()
{
  _uploading = true;
  _put = std::make_unique<lbdav::transfer> (_b.http (), "PUT", _url);
  _put->header ("Content-Type: application/octet-stream");
  _put->body_stream ();
  if (!_put->start ())
    {
      return _b.fail ("PUT", _url, _put->error ());
    }
  return status::ok;
}

status
webdav_writer::write (sdk::bytes data)
{
  if (_put)
    {
      if (!_put->send (std::string_view (
              reinterpret_cast<const char *> (data.data ()), data.size ())))
        {
          return _b.fail ("PUT", _url,
                          _put->ok ()
                              ? "HTTP " + std::to_string (_put->status ())
                              : _put->error ());
        }
      _size += data.size ();
      return status::ok;
    }
  return spool (data);
}

status
webdav_writer::spool (sdk::bytes data)
{
  const char *p = reinterpret_cast<const char *> (data.data ());
  if (!_file && _memory.size () + data.size () <= SPOOL_MEMORY)
    {
      _memory.append (p, data.size ());
      _size += data.size ();
      return status::ok;
    }
  const auto append = [this] (const char *bytes, std::size_t n)
    {
      if (n != 0 && std::fwrite (bytes, 1, n, _file.get ()) != n)
        {
          _b.host ().error ("cannot write spool file in "
                            + _b.spool_dir ().string ());
          return false;
        }
      return true;
    };
  if (!_file)
    {
      _file = lbdav::open_spool (_b.spool_dir ()
                                 / ("liteblob-webdav-" + random_suffix ()));
      if (!_file)
        {
          _b.host ().error ("cannot create spool file in "
                            + _b.spool_dir ().string ());
          return status::io;
        }
      if (!append (_memory.data (), _memory.size ()))
        {
          return status::io;
        }
      std::string ().swap (_memory);
    }
  if (!append (p, data.size ()))
    {
      return status::io;
    }
  _size += data.size ();
  return status::ok;
}

status
webdav_writer::upload_spooled ()
{
  _uploading = true;
  lbdav::transfer t (_b.http (), "PUT", _url);
  t.header ("Content-Type: application/octet-stream");
  if (_file)
    {
      if (std::fflush (_file.get ()) != 0
          || std::fseek (_file.get (), 0, SEEK_SET) != 0)
        {
          _b.host ().error ("cannot rewind spool file in "
                            + _b.spool_dir ().string ());
          return status::io;
        }
      t.body (_file.get (), _size);
    }
  else
    {
      t.body (std::move (_memory));
    }
  if (!t.start ())
    {
      return _b.fail ("PUT", _url, t.error ());
    }
  t.finish ();
  if (!t.ok ())
    {
      return _b.fail ("PUT", _url, t.error ());
    }
  if (!is_2xx (t.status ()))
    {
      return _b.fail ("PUT", _url, t.status ());
    }
  return status::ok;
}

status
webdav_writer::commit ()
{
  if (_put)
    {
      _put->finish ();
      if (!_put->ok ())
        {
          return _b.fail ("PUT", _url, _put->error ());
        }
      if (!is_2xx (_put->status ()))
        {
          return _b.fail ("PUT", _url, _put->status ());
        }
      _put.reset ();
      // A server without chunked uploads may answer with success but store
      // less.
      std::uint64_t stored = 0;
      if (const status s = _b.remote_size (_url, stored); s != status::ok)
        {
          return status::io;
        }
      if (stored != _size)
        {
          return _b.fail (
              "PUT", _url,
              "the server stored " + std::to_string (stored) + " of "
                  + std::to_string (_size)
                  + " bytes; it does not take chunked uploads (use "
                    "upload=spool or auto)");
        }
    }
  else if (const status s = upload_spooled (); s != status::ok)
    {
      return s;
    }
  _committed = true;
  return status::ok;
}

status
webdav_reader::read (sdk::mutable_bytes buffer, std::size_t &size)
{
  size = 0;
  if (!_t || buffer.empty ())
    {
      return status::ok;
    }
  auto *p = reinterpret_cast<char *> (buffer.data ());
  while (_skip > 0)
    {
      const std::size_t n
          = _t->read (p, static_cast<std::size_t> (
                             std::min<std::uint64_t> (_skip, buffer.size ())));
      if (n == 0)
        {
          break;
        }
      _skip -= n;
    }
  size = _t->read (p, buffer.size ());
  if (size == 0 && !_t->ok ())
    {
      return _b.fail ("GET", _url, _t->error ());
    }
  return status::ok;
}

} // namespace

LITEBLOB_PLUGIN (webdav_backend, "webdav", LB_WEBDAV_VERSION)
