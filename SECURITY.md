# Security Policy

## Supported Versions

Only the latest release receives security fixes.

## Reporting a Vulnerability

Please **do not** open a public GitHub issue for security vulnerabilities.

Use [GitHub's private vulnerability reporting](https://github.com/partoska/liteblob-webdav/security/advisories/new) to submit a report. You can expect:

- Acknowledgement within **168 hours**.
- A fix or mitigation plan within **90 days**, depending on severity.
- Credit in the release notes if you would like it.

## Scope

The plugin runs inside the LiteBlob server, holds the credentials of your
WebDAV account and reads what the WebDAV server answers. Please report
anything that lets a LiteBlob client, the WebDAV server or somebody on the
network:

- learn the password, for example from logs or error messages, or have it
  sent to another server;
- read, write or delete files outside the configured store and meta folders;
- get requests accepted without a valid TLS certificate at an `https://` URL;
- crash the server, read or write out of bounds, or make it use memory
  without limit, for example through a malformed XML answer;
- corrupt or lose objects, or have damaged data served as intact.

Running more than one writing server on a store is not supported and can
lose changes; that is a documented limit, not a vulnerability.

Also report a security problem in the libcurl that the Windows library
includes, if our latest release still has it.

Out of scope: `http://` URLs, which are meant for trusted networks,
credentials given as options instead of environment variables, and
vulnerabilities in the WebDAV server itself. Problems in LiteBlob belong to
[its own project](https://github.com/partoska/liteblob/security/policy).
