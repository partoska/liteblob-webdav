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

// Tests of the WebDAV plugin. The dav.* tests run offline. With
// WEBDAV_TEST_URL set (a collection the tests may write to, with
// WEBDAV_USERNAME and WEBDAV_PASSWORD when it needs them), the conformance
// kit and the webdav.* tests run against that server. Each test uses a
// new folder, deleted at the end. WEBDAV_TEST_DEPTHS (default "0") and
// WEBDAV_TEST_UPLOAD (auto, stream or spool; default the plugin's) choose what
// to test; WEBDAV_TEST_RETRIES sets the retries option (servers that
// throttle).

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <liteblob/liteblob.hpp>
#include <liteblob/testing/conformance.hpp>
#include <liteblob/testing/lbtest.hpp>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "dav.hpp"
#include "http.hpp"

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 * Definitions - offline tests
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

namespace
{

using liteblob::testing::detail::pattern;
using liteblob::testing::detail::put_object;
using liteblob::testing::detail::read_object;

// A PROPFIND answer with a prefix that varies per element, as some servers
// send it.
const std::string MIXED_PREFIXES = R"(<?xml version="1.0" encoding="utf-8"?>
<D:multistatus xmlns:D="DAV:" xmlns:ns0="DAV:">
<D:response xmlns:lp1="DAV:" xmlns:g0="DAV:">
<D:href>/lb_test/store/</D:href>
<D:propstat><D:prop><lp1:resourcetype><D:collection/></lp1:resourcetype>
<lp1:getlastmodified>Sun, 20 Dec 2026 19:05:29 GMT</lp1:getlastmodified>
</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat>
<D:propstat><D:prop><g0:getcontentlength/></D:prop>
<D:status>HTTP/1.1 404 Not Found</D:status></D:propstat>
</D:response>
<D:response xmlns:lp1="DAV:">
<D:href>/lb_test/store/0190f5e2-7c3a-7d1e-9b2a-5c6d7e8f3fa1</D:href>
<D:propstat><D:prop><lp1:resourcetype/>
<lp1:getcontentlength>48213</lp1:getcontentlength>
<lp1:getlastmodified>Sun, 20 Dec 2026 19:05:30 GMT</lp1:getlastmodified>
</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat>
</D:response>
<D:response><D:href>/lb_test/store/.tmp/</D:href>
<D:propstat><D:prop><D:resourcetype><D:collection/></D:resourcetype></D:prop>
<D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>
</D:multistatus>)";

// Absolute hrefs, lowercase prefixes, entities, a comment and CDATA.
const std::string OTHER = R"(<?xml version="1.0"?>
<!-- a server comment -->
<d:multistatus xmlns:d="DAV:">
  <d:response>
    <d:href>https://dav.example.com/my%20files/store/a1/</d:href>
    <d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype>
    </d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat>
  </d:response>
  <d:response>
    <d:href><![CDATA[/my%20files/store/a&b]]></d:href>
    <d:propstat><d:prop><d:resourcetype></d:resourcetype>
    <d:getcontentlength>0</d:getcontentlength></d:prop>
    <d:status>HTTP/1.1 200 OK</d:status></d:propstat>
  </d:response>
  <d:response>
    <d:href>/my%20files/store/x&amp;y&#x21;</d:href>
    <d:propstat><d:prop><d:resourcetype/></d:prop>
    <d:status>HTTP/1.1 200 OK</d:status></d:propstat>
  </d:response>
</d:multistatus>)";

std::vector<lbdav::entry>
parse_all (const std::string &xml, std::size_t piece = 0)
{
  std::vector<lbdav::entry> out;
  lbdav::multistatus_parser p (
      [&] (const lbdav::entry &e)
        {
          out.push_back (e);
          return true;
        });
  if (piece == 0)
    {
      LB_CHECK (p.feed (xml));
    }
  else
    {
      for (std::size_t i = 0; i < xml.size (); i += piece)
        {
          LB_CHECK (p.feed (std::string_view (xml).substr (i, piece)));
        }
    }
  LB_CHECK (p.complete ());
  return out;
}

LB_TEST (dav_multistatus_mixed_prefixes)
{
  const auto e = parse_all (MIXED_PREFIXES);
  LB_REQUIRE_EQ (e.size (), 3u);
  LB_CHECK_EQ (e[0].href, "/lb_test/store/");
  LB_CHECK (e[0].collection);
  LB_CHECK (!e[0].length); // Its getcontentlength came with 404.
  LB_CHECK (!e[1].collection);
  LB_CHECK (e[1].typed);
  LB_CHECK_EQ (e[1].length.value_or (0), 48213u);
  LB_CHECK_EQ (e[1].last_modified, "Sun, 20 Dec 2026 19:05:30 GMT");
  LB_CHECK (e[2].collection);
}

LB_TEST (dav_multistatus_other_servers)
{
  const auto e = parse_all (OTHER);
  LB_REQUIRE_EQ (e.size (), 3u);
  LB_CHECK (e[0].collection);
  LB_CHECK_EQ (lbdav::href_path (e[0].href), "/my files/store/a1");
  LB_CHECK_EQ (lbdav::last_segment (lbdav::href_path (e[1].href)), "a&b");
  LB_CHECK_EQ (e[1].length.value_or (9), 0u);
  LB_CHECK (!e[1].collection);
  LB_CHECK_EQ (lbdav::last_segment (lbdav::href_path (e[2].href)), "x&y!");
}

LB_TEST (dav_multistatus_in_pieces)
{
  for (std::size_t piece : { 1u, 2u, 7u, 64u })
    {
      const auto e = parse_all (MIXED_PREFIXES, piece);
      LB_REQUIRE_EQ (e.size (), 3u);
      LB_CHECK_EQ (e[1].length.value_or (0), 48213u);
      LB_CHECK_EQ (parse_all (OTHER, piece).size (), 3u);
    }
}

LB_TEST (dav_multistatus_stop_and_refuse)
{
  int calls = 0;
  lbdav::multistatus_parser stop ([&] (const lbdav::entry &)
                                    { return ++calls < 2; });
  LB_CHECK (!stop.feed (MIXED_PREFIXES));
  LB_CHECK (stop.stopped ());
  LB_CHECK_EQ (calls, 2);

  lbdav::multistatus_parser dtd ([] (const lbdav::entry &) { return true; });
  LB_CHECK (
      !dtd.feed ("<?xml version=\"1.0\"?><!DOCTYPE x [<!ENTITY a \"b\">]>"
                 "<multistatus/>"));
  LB_CHECK (!dtd.complete ());

  lbdav::multistatus_parser cut ([] (const lbdav::entry &) { return true; });
  LB_CHECK (cut.feed (MIXED_PREFIXES.substr (0, MIXED_PREFIXES.size () / 2)));
  LB_CHECK (!cut.complete ());

  lbdav::multistatus_parser junk ([] (const lbdav::entry &) { return true; });
  junk.feed ("<html><body>Login</body></html>");
  LB_CHECK (!junk.complete ());
}

// No entry with an unreadable type may disappear as a non-object file.
// A 404 for an optional property is covered by MIXED_PREFIXES above.
LB_TEST (dav_incomplete_listings)
{
  const auto rejected = [] (const std::string &xml)
    {
      lbdav::multistatus_parser p ([] (const lbdav::entry &) { return true; });
      for (const char &c : xml)
        {
          if (!p.feed (std::string_view (&c, 1)))
            {
              break;
            }
        }
      LB_CHECK (!p.stopped ());
      LB_CHECK (!p.complete ());
    };
  const std::string start = "<multistatus><response><href>/meta/ab/</href>";
  const std::string type = "<propstat><prop><resourcetype><collection/>"
                           "</resourcetype></prop>";
  const std::string ok = "<status>HTTP/1.1 200 OK</status></propstat>";
  const std::string denied = "<status>HTTP/1.1 403 Forbidden</status>";
  const std::string end = "</response></multistatus>";
  rejected ("<multistatus/>");
  rejected (start + denied + end);
  rejected (start + type + denied + "</propstat>" + end);
  rejected (start + type + ok + denied + end);
  rejected (start
            + "<propstat><prop><getcontentlength>1</getcontentlength>"
              "</prop>"
            + ok + end);
  rejected ("<multistatus><response>" + type + ok + end);
  rejected (start + type + ok + "</multistatus>");
  rejected (start + type + ok + end + "<multistatus/>");
  rejected (start + type + ok + "</response><response><href>/meta/cc/</href>"
            + denied + end);
}

LB_TEST (dav_publication_retries)
{
  const auto publish = lbdav::retry_mode::publish;
  for (const long code : { 500, 502, 503, 504 })
    {
      LB_CHECK (!lbdav::retryable ("MOVE", code, CURLE_OK));
      LB_CHECK (!lbdav::retryable ("PUT", code, CURLE_OK, publish));
      LB_CHECK (lbdav::retryable ("PUT", code, CURLE_OK));
    }
  for (const auto error :
       { CURLE_GOT_NOTHING, CURLE_OPERATION_TIMEDOUT, CURLE_RECV_ERROR,
         CURLE_PARTIAL_FILE, CURLE_SEND_ERROR })
    {
      LB_CHECK (!lbdav::retryable ("MOVE", 0, error));
      LB_CHECK (!lbdav::retryable ("PUT", 0, error, publish));
      LB_CHECK (lbdav::retryable ("PUT", 0, error));
    }
  LB_CHECK (lbdav::retryable ("PUT", 0, CURLE_COULDNT_CONNECT, publish));
  LB_CHECK (lbdav::retryable ("MOVE", 404, CURLE_OK));
  LB_CHECK (lbdav::retryable ("PUT", 429, CURLE_OK, publish));
  LB_CHECK (!lbdav::retryable ("MOVE", 412, CURLE_OK));
}

LB_TEST (dav_private_spool)
{
  namespace fs = std::filesystem;
  const auto path = fs::temp_directory_path ()
                    / ("liteblob-webdav-" + liteblob::new_id ());
  auto file = lbdav::open_spool (path);
  LB_REQUIRE (file != nullptr);
#ifndef _WIN32
  struct stat info{};
  LB_REQUIRE (::fstat (::fileno (file.get ()), &info) == 0);
  LB_CHECK ((info.st_mode & (S_IRWXG | S_IRWXO)) == 0);
  LB_CHECK (!fs::exists (path));
#endif
  LB_REQUIRE (std::fputs ("body", file.get ()) >= 0);
  LB_REQUIRE (std::fseek (file.get (), 0, SEEK_SET) == 0);
  LB_CHECK (std::fgetc (file.get ()) == 'b');
  file.reset ();
  LB_CHECK (!fs::exists (path));
  // An existing directory must survive an unsuccessful open.
  LB_REQUIRE (fs::create_directory (path));
  LB_CHECK (!lbdav::open_spool (path));
  LB_CHECK (fs::remove (path));
}

LB_TEST (dav_names)
{
  LB_CHECK (lbdav::is_uuid ("0190f5e2-7c3a-7d1e-9b2a-5c6d7e8f3fa1"));
  LB_CHECK (!lbdav::is_uuid ("0190F5E2-7C3A-7D1E-9B2A-5C6D7E8F3FA1"));
  LB_CHECK (!lbdav::is_uuid ("0190f5e2-7c3a-7d1e-9b2a-5c6d7e8f3fa1.ini"));
  LB_CHECK (lbdav::is_shard_name ("3f"));
  LB_CHECK (!lbdav::is_shard_name ("3F"));
  LB_CHECK (!lbdav::is_shard_name (".tmp"));
  const std::string id = "0190f5e2-7c3a-7d1e-9b2a-5c6d7e8f3fa1";
  const std::string random = ".0123456789abcdef";
  for (const std::string &ours : { id + random + ".ini", id + random + ".a",
                                   id + random + ".b", "store-id" + random })
    {
      LB_CHECK (lbdav::is_temp_name (ours));
    }
  for (const std::string &other :
       { id, id + ".ini", id + random, id + random + ".jpg",
         id + "-holiday.jpg", id + ".0123456789abcdeX.ini",
         "report" + random + ".ini", "store-id" + random + ".txt",
         std::string ("report.txt"), std::string () })
    {
      LB_CHECK (!lbdav::is_temp_name (other));
    }
  LB_CHECK_EQ (lbdav::shard (id, 0), "");
  LB_CHECK_EQ (lbdav::shard (id, 1), "a1/");
  LB_CHECK_EQ (lbdav::shard (id, 2), "3f/a1/");
}

LB_TEST (dav_paths)
{
  LB_CHECK_EQ (lbdav::encode_path ("my files/store"), "my%20files/store");
  LB_CHECK_EQ (lbdav::encode_path ("a+b&c"), "a%2Bb%26c");
  LB_CHECK_EQ (lbdav::decode_percent ("a%20b%zz%2"), "a b%zz%2");
  LB_CHECK_EQ (lbdav::href_path ("https://h:8080/a/b%20c/?x=1"), "/a/b c");
  LB_CHECK_EQ (lbdav::href_path ("/a/b c"), "/a/b c");
  LB_CHECK_EQ (lbdav::href_path ("http://h"), "");
  LB_CHECK (lbdav::valid_relative_path ("store"));
  LB_CHECK (lbdav::valid_relative_path ("a/b/store/"));
  LB_CHECK (!lbdav::valid_relative_path ("/store"));
  LB_CHECK (!lbdav::valid_relative_path ("a/../b"));
  LB_CHECK (!lbdav::valid_relative_path ("a//b"));
  LB_CHECK (!lbdav::valid_relative_path (""));
  LB_CHECK (!lbdav::valid_relative_path ("a\\b"));
}

LB_TEST (dav_layout)
{
  for (int d = 0; d <= 2; ++d)
    {
      for (const bool plain : { false, true })
        {
          const auto l
              = lbdav::parse_layout (lbdav::layout_text ({ d, plain }));
          LB_REQUIRE (l.has_value ());
          LB_CHECK_EQ (l->depth, d);
          LB_CHECK_EQ (l->plain, plain);
        }
    }
  const auto l = lbdav::parse_layout ("[layout]\nformat=1\ndepth=2\n");
  LB_REQUIRE (l.has_value ());
  LB_CHECK_EQ (l->depth, 2);
  LB_CHECK (l->plain); // Stores of earlier versions do not tell.
  LB_CHECK (!lbdav::parse_layout ("[other]\ndepth = 1\n"));
  LB_CHECK (!lbdav::parse_layout ("[layout]\ndepth = 3\n"));
  LB_CHECK (!lbdav::parse_layout ("[layout]\nformat = 2\ndepth = 1\n"));
  LB_CHECK (!lbdav::parse_layout ("[layout]\ndepth = 1\nformat = 99\n"));
}

LB_TEST (dav_entities)
{
  LB_CHECK_EQ (lbdav::decode_entities ("a&amp;b&lt;&gt;&quot;&apos;"),
               "a&b<>\"'");
  LB_CHECK_EQ (lbdav::decode_entities ("&#65;&#x42;&#x10D;"), "AB\xc4\x8d");
  LB_CHECK_EQ (lbdav::decode_entities ("&bogus; & &#xZZ;"),
               "&bogus; & &#xZZ;");
}

LB_TEST (webdav_bad_options)
{
  const auto opens = [] (liteblob::config cfg)
    {
      cfg.plugin = LB_WEBDAV_PLUGIN;
      return liteblob::store::open (cfg).ok ();
    };
  liteblob::config cfg;
  cfg.options["url"] = "ftp://example.com/dav";
  LB_CHECK (!opens (cfg));
  cfg.options["url"] = "https://user:secret@example.com/dav";
  LB_CHECK (!opens (cfg));
  cfg.options["url"] = "https://example.com/dav";
  cfg.options["uplaod"] = "stream";
  LB_CHECK (!opens (cfg));
  cfg.options.erase ("uplaod");
  cfg.options["depth"] = "3";
  LB_CHECK (!opens (cfg));
  cfg.options.erase ("depth");
  cfg.options["retries"] = "9";
  LB_CHECK (!opens (cfg));
  cfg.options.erase ("retries");
  cfg.options.erase ("depth");
  cfg.store = "../store";
  LB_CHECK (!opens (cfg));
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 * Definitions - tests against a server
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

std::string g_url;    // WEBDAV_TEST_URL without trailing slashes.
std::string g_upload; // auto, stream, spool, or empty for the default.
std::string g_run;    // Random name part of this run.
std::mutex g_mutex;
std::vector<std::string> g_folders; // To delete at the end.

std::string
env (const char *name, const char *fallback = "")
{
  const char *v = std::getenv (name);
  return v != nullptr && *v != '\0' ? v : fallback;
}

lbdav::client &test_client ();

// A config for an empty store, in a folder of its own. Emptying one folder
// for the next test does not do: some servers go on listing deleted files, or
// answering them, for a second or two.
liteblob::config
fresh_config (const std::string &depth)
{
  std::string folder;
  {
    std::lock_guard<std::mutex> guard (g_mutex);
    folder = "lbtest-" + g_run + "-d" + depth + "-"
             + std::to_string (g_folders.size ());
    g_folders.push_back (folder);
  }
  liteblob::config cfg;
  cfg.plugin = LB_WEBDAV_PLUGIN;
  cfg.store = folder + "/store";
  cfg.meta = folder + "/meta";
  cfg.options["url"] = g_url;
  cfg.options["depth"] = depth;
  if (!g_upload.empty ())
    {
      cfg.options["upload"] = g_upload;
    }
  if (const std::string retries = env ("WEBDAV_TEST_RETRIES");
      !retries.empty ())
    {
      cfg.options["retries"] = retries;
    }
  cfg.log = liteblob::stdio_log (liteblob::log_level::warn);
  return cfg;
}

lbdav::client &
test_client ()
{
  static lbdav::client http (
      []
        {
          lbdav::client_options o;
          o.username = env ("WEBDAV_USERNAME");
          o.password = env ("WEBDAV_PASSWORD");
          o.retries = 5;
          return o;
        }());
  return http;
}

// Deletes only the folders made for this run.
void
remove_folders ()
{
  auto &http = test_client ();
  for (const auto &f : g_folders)
    {
      // A partial delete (207) is tried again.
      lbdav::client::reply r;
      for (int attempt = 0; attempt < 4; ++attempt)
        {
          r = http.request ("DELETE", g_url + "/" + f + "/");
          if (r.status != 207)
            {
              break;
            }
        }
      if (r.status != 204 && r.status != 200 && r.status != 404)
        {
          lbtest::print (stderr, "cannot delete " + f + ": HTTP "
                                     + std::to_string (r.status) + "\n");
        }
    }
}

std::shared_ptr<liteblob::store>
open_store (const liteblob::config &cfg)
{
  auto st = liteblob::store::open (cfg);
  if (!st)
    {
      lbtest::print (stderr, "  cannot open: " + st.err ().what () + "\n");
    }
  LB_REQUIRE (st.ok ());
  return *st;
}

void
add_server_tests (const std::string &depth)
{
  const std::string prefix = "webdav" + depth;
  liteblob::testing::add_conformance_tests (
      prefix, [depth] { return fresh_config (depth); });

  // Bodies next to the metadata of another store would all look unused:
  // the two locations carry the same id, and others are refused.
  lbtest::add (prefix + ".refuses_other_metadata",
               [depth]
                 {
                   auto cfg = fresh_config (depth);
                   const std::string id = liteblob::new_id ();
                   put_object (*open_store (cfg), id, "mine");
                   auto wrong = cfg;
                   wrong.meta += "-other";
                   for (int i = 0; i < 2; ++i)
                     {
                       // First without metadata, then with that of another
                       // store.
                       const auto st = liteblob::store::open (wrong);
                       LB_REQUIRE (!st);
                       LB_CHECK_EQ (st.code (), liteblob::errc::invalid);
                       auto other = wrong;
                       other.store += "-other";
                       put_object (*open_store (other), id, "theirs");
                     }
                   LB_CHECK (read_object (*open_store (cfg), id) == "mine");
                   wrong.adopt = true;
                   LB_CHECK (liteblob::store::open (wrong).ok ());
                 });

  lbtest::add (prefix + ".read_only",
               [depth]
                 {
                   auto cfg = fresh_config (depth);
                   const std::string id = liteblob::new_id ();
                   put_object (*open_store (cfg), id, "kept");
                   cfg.read_only = true;
                   {
                     const auto st = open_store (cfg);
                     LB_CHECK (read_object (*st, id) == "kept");
                     LB_CHECK_EQ (st->put (id).code (),
                                  liteblob::errc::unsupported);
                   }
                   // A store that is not there is not made.
                   auto missing = cfg;
                   missing.store += "-missing";
                   for (int i = 0; i < 2; ++i)
                     {
                       LB_CHECK_EQ (liteblob::store::open (missing).code (),
                                    liteblob::errc::invalid);
                     }
                 });

  lbtest::add (prefix + ".needs_the_layout_file",
               [depth]
                 {
                   auto cfg = fresh_config (depth);
                   const std::string id = liteblob::new_id ();
                   put_object (*open_store (cfg), id, "kept");
                   const std::string url = cfg.options.at ("url") + "/"
                                           + cfg.store + "/.liteblob";
                   auto &http = test_client ();
                   auto layout = http.request ("GET", url);
                   LB_REQUIRE_EQ (layout.status, 200L);
                   // Without this the test says nothing about LiteBlob.
                   const long gone = http.request ("DELETE", url).status;
                   LB_REQUIRE (gone == 200L || gone == 204L);
                   for (const bool read_only : { true, false })
                     {
                       cfg.read_only = read_only;
                       // Some servers show the deleted file a little longer.
                       auto code = liteblob::store::open (cfg).code ();
                       for (int i = 0;
                            i < 20 && code != liteblob::errc::invalid; ++i)
                         {
                           std::this_thread::sleep_for (
                               std::chrono::milliseconds (250));
                           code = liteblob::store::open (cfg).code ();
                         }
                       LB_CHECK_EQ (code, liteblob::errc::invalid);
                     }
                   http.request ("PUT", url, {}, &layout.body);
                   LB_CHECK (read_object (*open_store (cfg), id) == "kept");
                 });

  // 3 MiB in 64 KiB pieces (with upload=spool, over the in-memory limit,
  // so through a file), read back in an offset range too.
  lbtest::add (prefix + ".big_object",
               [depth]
                 {
                   auto cfg = fresh_config (depth);
                   cfg.limit = 16ull * 1024 * 1024;
                   auto st = open_store (cfg);
                   const std::string data = pattern (3 * 1024 * 1024 + 11, 5);
                   const std::string id = liteblob::new_id ();
                   auto info = put_object (*st, id, data, {}, 64 * 1024);
                   LB_CHECK_EQ (info.size, data.size ());
                   LB_CHECK (read_object (*st, id) == data);
                   auto part = st->get (id, 2 * 1024 * 1024 + 5, 1000);
                   LB_REQUIRE (part.ok ());
                   auto bytes = part->read_all ();
                   LB_REQUIRE (bytes.ok ());
                   LB_CHECK (*bytes
                             == data.substr (2 * 1024 * 1024 + 5, 1000));
                 });

  // A second store on the same folder sees the objects of the first.
  lbtest::add (prefix + ".reopen",
               [depth]
                 {
                   auto cfg = fresh_config (depth);
                   const std::string id = liteblob::new_id ();
                   {
                     auto st = open_store (cfg);
                     liteblob::write_options o;
                     o.tags = { { "kind", "test" } };
                     o.content_type = "text/plain";
                     put_object (*st, id, "persisted", o);
                   }
                   auto st = open_store (cfg);
                   LB_CHECK_EQ (read_object (*st, id), "persisted");
                   auto info = st->head (id);
                   LB_REQUIRE (info.ok ());
                   LB_CHECK_EQ (info->content_type, "text/plain");
                   LB_CHECK_EQ (info->tags.at ("kind"), "test");
                   auto ids = st->list ();
                   LB_REQUIRE (ids.ok ());
                   LB_CHECK (*ids == std::vector<std::string>{ id });
                 });

  // Objects of earlier versions: a body named by the id alone, with or
  // without metadata, is read, listed, replaced and deleted whole.
  lbtest::add (
      prefix + ".plain_bodies",
      [depth]
        {
          auto cfg = fresh_config (depth);
          open_store (cfg); // Makes the folders.
          auto &http = test_client ();
          const std::string store = g_url + "/" + cfg.store + "/";
          const std::string tags = g_url + "/" + cfg.meta + "/";
          const std::string layout
              = "[layout]\nformat = 1\ndepth = " + depth + "\n";
          LB_REQUIRE (
              http.request ("PUT", store + ".liteblob", {}, &layout).status
              < 300);
          const std::string tagged = liteblob::new_id ();
          const std::string bare = liteblob::new_id ();
          const auto place
              = [&] (const std::string &root, const std::string &id,
                     const std::string &ext, const std::string &data)
            {
              const std::string shard = lbdav::shard (id, depth[0] - '0');
              for (std::size_t end = shard.find ('/');
                   end != std::string::npos; end = shard.find ('/', end + 1))
                {
                  http.request ("MKCOL", root + shard.substr (0, end + 1));
                }
              const long code
                  = http.request ("PUT", root + shard + id + ext, {}, &data)
                        .status;
              LB_REQUIRE (code >= 200 && code < 300);
              return root + shard + id + ext;
            };
          const std::string body = place (store, tagged, "", "plain");
          place (tags, tagged, ".ini",
                 "[meta]\nformat=1\nsize=5\n[tags]\nk=v\n");
          place (store, bare, "", "bare");

          auto st = open_store (cfg);
          LB_CHECK_EQ (st->list ().value ().size (), 2u);
          LB_CHECK_EQ (read_object (*st, tagged), "plain");
          LB_CHECK_EQ (st->head (tagged).value ().tags.at ("k"), "v");
          LB_CHECK_EQ (read_object (*st, bare), "bare");
          LB_REQUIRE (st->update_tags (bare, { { "n", "1" } }).ok ());
          LB_CHECK_EQ (read_object (*st, bare), "bare");
          put_object (*st, tagged, "versioned");
          LB_CHECK_EQ (read_object (*st, tagged), "versioned");
          LB_CHECK_EQ (http.request ("GET", body).status, 404);
          LB_REQUIRE (st->remove (tagged).ok ());
          LB_REQUIRE (st->remove (bare).ok ());
          LB_CHECK (st->list ().value ().empty ());
        });

  // Metadata where no lookup finds it: neither a listing nor a sweep may go
  // on as if there were none.
  lbtest::add (
      prefix + ".misplaced_files_hide_nothing",
      [depth]
        {
          auto cfg = fresh_config (depth);
          const std::string id = "0190f5e2-7c3a-7d1e-9b2a-5c6d7e8f3fa1";
          auto st = open_store (cfg);
          put_object (*st, id, "kept");
          auto &http = test_client ();
          const std::string meta = g_url + "/" + cfg.meta + "/";
          const std::string home = lbdav::shard (id, depth[0] - '0');
          const auto r = http.request ("GET", meta + home + id + ".ini");
          LB_REQUIRE_EQ (r.status, 200L);
          LB_REQUIRE (http.request ("DELETE", meta + home + id + ".ini").status
                      < 300);
          for (const std::string where :
               { "", "cc/", "cc/cc/", "3f/a1/a1/", "meta/", "@eaDir/" })
            {
              if (where == home)
                {
                  continue;
                }
              for (std::size_t end = where.find ('/');
                   end != std::string::npos; end = where.find ('/', end + 1))
                {
                  http.request ("MKCOL", meta + where.substr (0, end + 1));
                }
              const std::string file = meta + where + id + ".ini";
              LB_REQUIRE (http.request ("PUT", file, {}, &r.body).status
                          < 300);
              // A folder of the server's own does not count.
              const bool foreign = where == "@eaDir/";
              LB_CHECK_EQ (
                  st->list ([] (std::string_view) { return true; }).code (),
                  foreign ? liteblob::errc::ok : liteblob::errc::io);
              liteblob::sweep_options o;
              o.min_age_ms = 0;
              o.dry_run = true;
              LB_CHECK_EQ (st->sweep (o).code (),
                           foreign ? liteblob::errc::ok : liteblob::errc::io);
              LB_REQUIRE (http.request ("DELETE", file).status < 300);
            }
          // In its folder, but among the bodies.
          const std::string among
              = g_url + "/" + cfg.store + "/" + home + id + ".ini";
          LB_REQUIRE (http.request ("PUT", among, {}, &r.body).status < 300);
          LB_CHECK_EQ (st->confirm ().code (), liteblob::errc::io);
          LB_REQUIRE (http.request ("DELETE", among).status < 300);
          LB_REQUIRE (
              http.request ("PUT", meta + home + id + ".ini", {}, &r.body)
                  .status
              < 300);
          LB_CHECK (st->confirm ().ok ());
        });

  // The layout file keeps the depth a store was made with.
  lbtest::add (prefix + ".layout_kept",
               [depth]
                 {
                   auto cfg = fresh_config (depth);
                   open_store (cfg);
                   cfg.options["depth"] = depth == "2" ? "1" : "2";
                   LB_CHECK (!liteblob::store::open (cfg).ok ());
                   cfg.options.erase ("depth");
                   open_store (cfg);
                 });
}

} // namespace

int
main (int argc, char **argv)
{
  g_url = env ("WEBDAV_TEST_URL");
  while (!g_url.empty () && g_url.back () == '/')
    {
      g_url.pop_back ();
    }
  if (!g_url.empty ())
    {
      g_upload = env ("WEBDAV_TEST_UPLOAD");
      std::mt19937_64 rng (std::random_device{}());
      g_run = std::to_string (rng () % 1000000000);
      const std::string depths = env ("WEBDAV_TEST_DEPTHS", "0");
      for (const char d : depths)
        {
          if (d >= '0' && d <= '2')
            {
              add_server_tests (std::string (1, d));
            }
        }
    }
  else
    {
      lbtest::print (
          stdout, "WEBDAV_TEST_URL is not set: only the offline tests run.\n");
    }
  const int status = lbtest::run (argc, argv);
  if (!g_url.empty ())
    {
      remove_folders ();
    }
  return status;
}
