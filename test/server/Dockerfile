#
# LiteBlob WebDAV plugin - Stores LiteBlob objects on a WebDAV server.
# Copyright (C) 2026 Fabrika Charvat s.r.o. All rights reserved.
# Developed by Partoska Laboratory team, <https://lab.partoska.com>
#
# MIT License
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to
# deal in the Software without restriction, including without limitation the
# rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
# sell copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in
# all copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
# FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
# IN THE SOFTWARE.
#
# You can contact the author(s) via email at ask <at> partoska.com.
#

# A WebDAV server for the tests: Apache with mod_dav and Basic
# authentication (user "test", password "test"), at http://<host>:8080/dav/.
#
#   docker build -t liteblob-webdav-test test/server
#   docker run -d --rm -p 8080:8080 --name dav liteblob-webdav-test

FROM debian:trixie-slim
RUN apt-get update \
    && apt-get install -y --no-install-recommends apache2 apache2-utils \
    && rm -rf /var/lib/apt/lists/* \
    && a2enmod dav dav_fs auth_basic authn_file rewrite \
    && sed -i 's/^Listen 80$/Listen 8080/' /etc/apache2/ports.conf \
    && a2dissite 000-default \
    && mkdir -p /srv/dav /var/lock/apache2 \
    && chown www-data:www-data /srv/dav /var/lock/apache2 \
    && htpasswd -bc /etc/apache2/dav.passwd test test
COPY dav.conf /etc/apache2/sites-enabled/dav.conf
EXPOSE 8080
CMD ["apache2ctl", "-D", "FOREGROUND"]
