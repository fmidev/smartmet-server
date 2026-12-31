%define DIRNAME server
%define SPECNAME smartmet-%{DIRNAME}
Summary: SmartMet HTTP server
Name: %{SPECNAME}
Version: 26.12.31
Release: 1%{?dist}.fmi
License: MIT
Group: System Environment/Daemons
URL: https://github.com/fmidev/smartmet-server
Source0: smartmet-server.tar.gz
BuildRoot: %{_tmppath}/%{name}-%{version}-%{release}-root-%(%{__id_u} -n)

%define smartmetd_user smartmet-server

%if 0%{?rhel} && 0%{rhel} < 9
%define smartmet_boost boost169
%else
%define smartmet_boost boost
%endif

%define smartmet_fmt_min 12.0.0
%define smartmet_fmt_max 13.0.0
%define smartmet_fmt fmt-libs >= %{smartmet_fmt_min}, fmt-libs < %{smartmet_fmt_max}
%define smartmet_fmt_devel fmt-devel >= %{smartmet_fmt_min}, fmt-devel < %{smartmet_fmt_max}

BuildRequires: rpm-build
BuildRequires: gcc-c++
BuildRequires: make
BuildRequires: %{smartmet_boost}-devel
BuildRequires: elfutils-devel
BuildRequires: %{smartmet_fmt_devel}
BuildRequires: openssl-devel
BuildRequires: systemd
BuildRequires: smartmet-library-macgyver-devel >= 26.12.3-3
BuildRequires: smartmet-library-spine-devel >= 26.12.30-1
BuildRequires: smartmet-library-gis-devel >= 26.12.21-2
Requires: %{smartmet_boost}-iostreams
Requires: %{smartmet_boost}-program-options
Requires: %{smartmet_boost}-regex
Requires: %{smartmet_boost}-system
Requires: %{smartmet_boost}-thread
Requires: %{smartmet_fmt}
Requires: glibc
Requires: jemalloc
Requires: openssl-libs
Requires: smartmet-library-macgyver >= 26.12.3-3
Requires: smartmet-library-spine >= 26.12.30-1
Requires: smartmet-library-gis >= 26.12.21-2
Provides: smartmetd
Obsoletes: smartmet-brainstorm-server < 16.11.1
Obsoletes: smartmet-brainstorm-server-debuginfo < 16.11.1

Requires(pre): shadow-utils

#TestRequires: /bin/bash
#TestRequires: gcc-c++
#TestRequires: make
#TestRequires: python3
#TestRequires: curl >= 7.42.0
#TestRequires: smartmet-utils-devel
#TestRequires: smartmet-library-macgyver-devel >= 26.12.3-3
#TestRequires: smartmet-library-spine-devel >= 26.12.30-1
# procps-ng provides pgrep used in the server tests
#TestRequires: procps-ng
# The certificate of the TLS handshake test is made with the openssl command
#TestRequires: openssl

%description
SmartMet server

%prep

%setup -q -n %{SPECNAME}

%build
make %{_smp_mflags}

%install
%makeinstall
# Note: directory /brainstorm/cache currently needed for frontend os not created here

%clean
rm -rf $RPM_BUILD_ROOT

%pre
if getent passwd %{smartmetd_user} >/dev/null; then
    smartmetd_group=$(/bin/id -g -n %{smartmetd_user})
else
    smartmetd_group=%{smartmetd_user}
    getent group ${smartmetd_group} >/dev/null || groupadd -r ${smartmetd_group}
    useradd -r -g ${smartmetd_group} -d / -s /sbin/nologin \
            -c "SmartMet Server" %{smartmetd_user}
fi

%files
%defattr(0755,root,root,0755)
%{_sbindir}/smartmetd
%defattr(0644,root,root,0755)
%config(noreplace) %{_sysconfdir}/logrotate.d/smartmet-server
%{_sysconfdir}/smartmet
%dir %{_datadir}/smartmet/config-schema
%{_datadir}/smartmet/config-schema/server.json

%post

mkdir -p /var/log/smartmet
mkdir -p /var/smartmet

# Ensure that directories have right group and owner
smartmetd_group=$(/bin/id -g -n %{smartmetd_user})
for dir in %{_localstatedir}/log/smartmet %{_localstatedir}/smartmet /brainstorm/cache; do
    if test -d $dir ; then
        if test "$(/bin/stat --format=%G:%U $dir)" != "${smartmetd_group}:%{smartmetd_user}" ; then
            echo "### Changing group:owner of $dir to ${smartmetd_group}:%{smartmetd_user}"
            chown -Rv %{smartmetd_user}:${smartmetd_group} $dir
        fi
    fi
done

%changelog
* Thu Dec 31 2026 Andris Pavēnis <andris.pavenis@fmi.fi> 26.12.31-1.fmi
- Fix race when timeout handler closes socket

* Wed Dec 30 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> - 26.12.30-1.fmi
- A backend reporting high load prints the URLs and durations of its active requests to stderr, at most once per activerequests.high_load_report_interval seconds (default 300)

* Mon Dec 28 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> - 26.12.28-2.fmi
- The read handler and the timeout handler of a connection are no longer run at the same time

* Mon Dec 28 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> - 26.12.28-1.fmi
- A repeated gzip parameter is accepted instead of closing the connection
- A 501 response is sent when a handler does not set the status
- The content of stock replies is not sent in responses to HEAD requests
- The connection is closed instead of writing a 503 response into a streamed body

* Sat Dec 26 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> - 26.12.26-1.fmi
- The work needed for reading a request no longer depends on the number of pieces it arrives in
- Wait a while before accepting connections again if the process is out of file descriptors, and log it
- Requests which timed out while waiting for a worker are not handled anymore
- TLS connections are closed without a reply if the handshake does not finish in time
- Logging an out of memory error no longer waits for locks the thread may hold

* Thu Dec 24 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> - 26.12.24-1.fmi
- With cancel_on_disconnect enabled, a request whose client has disconnected while the request waited in the queue is no longer passed to the plugin
- The server reacts to SIGTERM and SIGINT at once instead of within a second

* Mon Dec 21 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> - 26.12.21-2.fmi
- An out of memory error now fails only the allocation which ran out of memory, as intended, instead of terminating the server every time
- A connection closed by the client is closed at once instead of staying open until the keep-alive timeout, so such connections no longer fill the connection limit

* Mon Dec 21 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> - 26.12.21-1.fmi
- Register the GDAL drivers through Fmi::gdalRegisterAll(): concurrent GDALAllRegister() calls from parallel engine and plugin threads corrupted the heap
- Link with smartmet-library-gis for it

* Tue Dec  8 2026 Andris Pavēnis <andris.pavenis@fmi.fi> 26.12.8-1.fmi
- Repackage

* Fri Dec 04 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> - 26.12.4-1.fmi
- Added a schema of the configuration settings, installed as /usr/share/smartmet/config-schema/server.json
- The request cancellation settings request_timeout and cancel_on_disconnect are in spine's schema: spine reads them now

* Thu Dec 3 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> - 26.12.3-2.fmi
- Rebuilt to include the ThreadPool, WorkQueue and WorkerPool fixes of macgyver 26.12.3-3

* Thu Dec 3 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> - 26.12.3-1.fmi
- Repackaged due to the ABI change of the date library in macgyver

* Thu Nov 26 2026 Andri Pavenis <andri.pavenis@fmi.fi> - 26.11.26-1.fmi
- Improve request cancelation support (timeout, dropped connections)

* Thu Nov 19 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> - 26.11.19-1.fmi
- Fixed the request header size limit (maxheadersize) to depend only on the size of the header
  section. Requests between the limit and about 8 kB over it used to be accepted or rejected
  with 431 depending on how the bytes happened to arrive
- Raised the default of maxheadersize from 16384 to 65536 bytes
- Requests the server rejects before they reach a handler (431, 413, 400, 417, high load and
  full queue 503) are now written to the access log of the handler they were for

* Fri Nov 13 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> - 26.11.13-1.fmi
- Include cleanup: files include what they use, unnecessary includes removed. No functional changes

* Wed Nov 11 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> - 26.11.11-1.fmi
- Fixed typos in messages, comments and identifiers

* Fri Nov 6 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> - 26.11.6-1.fmi
- Include the headers used directly instead of relying on transitive includes
- Rebuilt against the new macgyver AsyncTaskGroup ABI
- Rebuilt against the new spine Reactor layout

* Sat Oct 24 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> - 26.10.24-1.fmi
- Without a trustedproxies setting X-Forwarded-For is trusted from loopback and private network peers only

* Mon Oct 19 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> - 26.10.17-2.fmi
- Repackaged: simultaneous CI runs corrupted the 26.10.17-1 RPMs
* Sat Oct 17 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> - 26.10.17-1.fmi
- Split functions with a cognitive complexity above 25 into smaller helpers, no functional changes

* Fri Oct 16 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> - 26.10.16-1.fmi
- Fixed compiler warnings and clang-tidy findings (unused code, unreachable code, empty statements, member initialization, parameter passing, noexcept), no functional changes

* Thu Oct 15 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> - 26.10.15-1.fmi
- Fixed mechanical clang-tidy findings (internal linkage, unused parameters, initialization, redundant code), no functional changes
- Requires 26.10.15 versions of spine due to their ABI changes
- Fixed clang-tidy style findings (loops, nested conditionals, dead code)
- Fixed clang-tidy correctness findings (member initialization, rule of five, printf formats, dead stores)

* Sun Oct 11 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> - 26.10.11-1.fmi
- Keep a Vary header set by a plugin and append Accept-Encoding to it instead of replacing it
- Report a failure to disable Nagle's algorithm and ignore socket shutdown errors explicitly

* Sat Oct 03 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> - 26.10.3-1.fmi
- Set LC_NUMERIC once at startup
- Pass the original HEAD method to the access log
- Shut down in order on SIGHUP

* Tue Sep 29 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> - 26.9.29-1.fmi
- Content encoding negotiation now honours quality values. A response is no
  longer compressed with a coding the client refused: "Accept-Encoding: gzip,
  deflate, zstd;q=0" was answered with zstd, which clients unable to decode it
  reported as corrupt output
- "Accept-Encoding: *" is answered with gzip rather than zstd, as it states
  that any coding is acceptable rather than that the newest one is preferred
- The entity-tag of a compressed response now names its content coding
  ("abc-timeseries+gzip"), so that the encodings of one resource no longer
  share an entity-tag (RFC 9110 4.3.4). A shared entity-tag made a caching
  proxy (Squid) answer requests with empty bodies
- The ETag of a 304 Not Modified is the If-None-Match entity-tag that matched,
  naming the variant the client holds instead of the coding independent tag of
  the data
- New 'compresscodings' setting lists the content codings the server offers, in
  preference order (default "zstd,gzip"). Narrowing it to "gzip" takes zstd out
  of use without a rebuild; an unknown coding name stops the server at startup.
  The startup report prints the offered codings

* Sat Sep 26 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> - 26.9.26-1.fmi
- Security: X-Forwarded-For is believed only from peers matching the new "trustedproxies"
  setting (IP filter syntax: patterns, exact addresses, CIDR, IPv6), and the client IP is the
  right-most untrusted hop instead of the client-chosen left-most one. The unset default trusts
  every IPv4 peer for backward compatibility and prints a warning at startup.

* Thu Sep 24 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> - 26.9.24-1.fmi
- Repackaged due to base library changes

* Wed Sep  2 2026 Andris Pavēnis <andris.pavenis@fmi.fi> 26.9.2-1.fmi
- Send a streamed response's headers with its first chunk in case of chunked response

* Sat Aug 29 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> 26.8.29-1.fmi
- Close the connection without the terminal chunk when a chunked stream fails mid-body,
  so a backend dying mid-response is not framed as a complete message
- Never re-compress a response that already carries a Content-Encoding header
- Fix a race where a timeout-timer firing could overtake a concurrent re-arm and
  inject a spurious 408 into a healthy persistent connection
- Report chunked stream completion to the backend heartbeat hooks

* Fri Aug 21 2026 Andris Pavēnis <andris.pavenis@fmi.fi> 26.8.21-1.fmi
- Set TCP_NODELAY on accepted connections

* Mon Aug 17 2026 Andris Pavēnis <andris.pavenis@fmi.fi> 26.8.17-1.fmi
- Add HTTP 1.1 keep-alive support

* Thu Jul 30 2026 Andris Pavēnis <andris.pavenis@fmi.fi> 26.7.30-2.fmi
- Destroy thread pools before unloading plugins on shutdown

* Tue Jul 14 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> - 26.7.14-1.fmi
- Added zstd response compression, preferred over gzip when the client advertises
  it in Accept-Encoding. Compression now uses faster levels: zstd at its default
  level and gzip at level 3, avoiding zlib's slow deflate_slow lazy matcher used
  by the previous gzip default level 6.

* Thu Jul 09 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> - 26.7.9-1.fmi
- Security audit fixes (BRAINSTORM-3396):
- No longer print the SSL encryption password to stdout
- Request dumps now log the first 25 characters of the body instead of everything after them
- Made hasTimedOut and itsShutdownRequested atomic to fix data races
- Replaced the select() call in the main loop with sleep_for

* Tue Jun 30 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> - 26.6.30-2.fmi
- Repackaged since the Options structure changed

* Fri Jun 26 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> 26.6.26-1.fmi
- Thread naming: Renamed the reactor-init and server-run tasks and the worker threads to srv-wrk-NNNN

* Wed Jun 24 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> 26.6.24-1.fmi
- Streamed/chunked responses now log the real body size and total
  execution time. AsyncConnection accumulates the body bytes sent
  across all chunks (excluding chunk framing) and, once the final
  chunk has been sent (or the stream aborts on a send error / client
  disconnect), fires the Response's deferred access-log finalizer
  with that total. Previously a streamed download logged a bogus
  byte count and only its handler-setup time. Requires
  smartmet-library-spine >= 26.6.15.

* Thu Apr 16 2026 Andris Pavēnis <andris.pavenis@fmi.fi> 26.4.16-2.fmi
- Add optional períodic logging of used memory amount

* Mon Apr 13 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> - 26.4.13-1.fmi
- Append stale Cache-Control headers to keep clients somewhat alive

* Mon Mar  9 2026 Andris Pavēnis <andris.pavenis@fmi.fi> 26.3.9-1.fmi
- Support using ephemeral ports (perhaps only for testing)

* Wed Feb  4 2026 Andris Pavēnis <andris.pavenis@fmi.fi> 26.2.4-1.fmi
- Update to proj-9.7, gdal-3.12, fmt-12

* Thu Jan  8 2026 Andris Pavēnis <andris.pavenis@fmi.fi> 26.1.8-1.fmi
- Repackage due smartmet-library-spine ABI changes (HandlerView)

* Fri Jan  2 2026 Mika Heiskanen <mika.heiskanen@fmi.fi> 26.1.2-1.fmi
- Fixed backtrace printing

* Tue Dec  2 2025 Andris Pavēnis <andris.pavenis@fmi.fi> 25.12.2-1.fmi
- Support configuring server thread count (instead of hardcoded value 6)

* Mon Oct 27 2025 Andris Pavēnis <andris.pavenis@fmi.fi> 25.10.27-1.fmi
- Repackage due to smartmet-library-spine ABI changes

* Tue Sep  9 2025 Andris Pavēnis <andris.pavenis@fmi.fi> 25.9.9-1.fmi
- Do not link with libjemalloc. Do not set CAP_NET_BIND_SERVICE

* Thu Aug 21 2025 Andris Pavēnis <andris.pavenis@fmi.fi> 25.8.21-1.fmi
- Kill smartmetd with SIGKILL if shutdown lasts too long

* Wed Aug 20 2025 Andris Pavēnis <andris.pavenis@fmi.fi> 25.8.20-1.fmi
- Remove setting coredump_filter

* Tue May 13 2025 Andris Pavēnis <andris.pavenis@fmi.fi> 25.5.13-1.fmi
- Repackage due sto smartmet-library-spine ABI changes

* Wed Apr  9 2025 Andris Pavēnis <andris.pavenis@fmi.fi> 25.4.9-1.fmi
- Update out of memery handler to get more disgnostic information

* Tue Feb 18 2025 Andris Pavēnis <andris.pavenis@fmi.fi> 25.2.18-1.fmi
- Update to gdal-3.10, geos-3.13 and proj-9.5

* Tue Feb  4 2025 Andris Pavēnis <andris.pavenis@fmi.fi> 25.2.4-1.fmi
- Do not try to enable/disable non-existing (removed) smartmet-server.service

* Wed Nov 27 2024 Andris Pavēnis <andris.pavenis@fmi.fi> 24.11.27-1.fmi
- Repackage due to smartmet-library-macgyver changes

* Fri Nov  8 2024 Andris Pavēnis <andris.pavenis@fmi.fi> 24.11.8-1.fmi
- Repackage due to smartmet-library-spine ABI changes

* Wed Aug  7 2024 Andris Pavēnis <andris.pavenis@fmi.fi> 24.8.7-1.fmi
- Update to gdal-3.8, geos-3.12, proj-94 and fmt-11

* Tue Jul 30 2024 Andris Pavēnis <andris.pavenis@fmi.fi> 24.7.30-1.fmi
- Repackage due smartmet-library-macgyver changes

* Mon Jul 22 2024 Andris Pavēnis <andris.pavenis@fmi.fi> 24.7.22-1.fmi
- Replace BOOST_FOREACH and boost::array

* Fri Jul 12 2024 Andris Pavēnis <andris.pavenis@fmi.fi> 24.7.12-1.fmi
- Replace many boost library types with C++ standard library ones

* Thu May 16 2024 Andris Pavēnis <andris.pavenis@fmi.fi> 24.5.16-1.fmi
- Clean up boost date-time uses

* Mon May  6 2024 Andris Pavēnis <andris.pavenis@fmi.fi> 24.5.6-1.fmi
- Use Date library (https://github.com/HowardHinnant/date) instead of boost date_time

* Thu Feb 22 2024 Mika Heiskanen <mika.heiskanen@fmi.fi> - 24.2.22-1.fmi
- Do not use admin pool for frontends

* Mon Jan 29 2024 Mika Heiskanen <mheiskan@rhel8.dev.fmi.fi> - 24.1.29-1.fmi
- Moved systemd files to backend/frontend plugins

* Tue Dec  5 2023 Mika Heiskanen <mika.heiskanen@fmi.fi> - 23.12.5-1.fmi
- Added a separate thread pool for admin queries

* Wed Aug 30 2023 Mika Heiskanen <mika.heiskanen@fmi.fi> - 23.8.30-1.fmi
- Fixed reportInfo() to actually print something

* Fri Jul 28 2023 Andris Pavēnis <andris.pavenis@fmi.fi> 23.7.28-1.fmi
- Repackage due to bulk ABI changes in macgyver/newbase/spine

* Tue Jul 18 2023 Mika Heiskanen <mika.heiskanen@fmi.fi> - 23.7.18-1.fmi
- RHEL7/RHEL8 systemd does not support CoredumpFilter, commented out the setting

* Fri Jul 14 2023 Mika Heiskanen <mika.heiskanen@fmi.fi> - 23.7.14-1.fmi
- Improved coredump_filter handling
- Added more systemd settings for handling coredumps

* Thu Apr 27 2023 Andris Pavēnis <andris.pavenis@fmi.fi> 23.4.27-1.fmi
- Repackage due to macgyver ABI changes (AsyncTask, AsyncTaskGroup)

* Tue Mar 21 2023 Mika Heiskanen <mika.heiskanen@fmi.fi> - 23.3.21-1.fmi
- Disable swapping in systemd settings

* Mon Mar  6 2023 Mika Heiskanen <mika.heiskanen@fmi.fi> - 23.3.6-1.fmi
- Silenced CodeChecker warnings

* Wed Feb  1 2023 Andris Pavēnis <andris.pavenis@fmi.fi> 23.2.1-2.fmi
- Run smartmet-server as non-root user (iteration 2)

* Wed Feb  1 2023 Andris Pavēnis <andris.pavenis@fmi.fi> 23.2.1-1.fmi
- Run smartmet-server as non-root user

* Tue Jan 10 2023 Mika Heiskanen <mika.heiskanen@fmi.fi> - 23.1.10-1.fmi
- Updated stack trace generation via Google's Backward header

* Mon Dec  5 2022 Andris Pavēnis <andris.pavenis@fmi.fi> 22.12.5-1.fmi
- Pass OPTIONS requests to plugins (except OPTIONS *)

* Thu Dec  1 2022 Andris Pavēnis <andris.pavenis@fmi.fi> 22.12.1-1.fmi
- Support passing of HTTP OPTIONS request to plugins when requested by plugin

* Mon Nov 28 2022 Mika Heiskanen <mika.heiskanen@fmi.fi> - 22.11.28-1.fmi
- Silenced compiler warnings

* Fri Nov 25 2022 Andris Pavēnis <andris.pavenis@fmi.fi> 22.11.25-1.fmi
- Initial OPTIONS request support

* Mon Nov  7 2022 Mika Heiskanen <mika.heiskanen@fmi.fi> - 22.11.7-1.fmi
- Added option gzip=1 to force compression except for PNG, WEBP and PDF.

* Wed Oct  5 2022 Mika Heiskanen <mika.heiskanen@fmi.fi> - 22.10.5-2.fmi
- Do not use boost::noncopyable

* Wed Oct  5 2022 Mika Heiskanen <mika.heiskanen@fmi.fi> - 22.10.5-1.fmi
- Fixed admin queries to work in high load situations

* Fri Aug 19 2022 Mika Heiskanen <mika.heiskanen@fmi.fi> - 22.8.19-1.fmi
- Repackaged since Options struct defaults changed

* Wed Aug 17 2022 Mika Heiskanen <mika.heiskanen@fmi.fi> - 22.8.17-1.fmi
- Always use fast thread pool if slow pool is configured to size zero

* Mon Aug  8 2022 Mika Heiskanen <mika.heiskanen@fmi.fi> - 22.8.8-1.fmi
- New command line option --coredump_filter

* Fri Aug  5 2022 Andris Pavēnis <andris.pavenis@fmi.fi> 22.8.5-1.fmi
- Repackage due to SmartMet::Spine::Reactor ABI changes

* Fri Jul 29 2022 Andris Pavēnis <andris.pavenis@fmi.fi> 22.7.29-1.fmi
- Repackage due to SmartMet::Spine::Reactor ABI changes

* Thu Jul 28 2022 Andris Pavēnis <andris.pavenis@fmi.fi> 22.7.28-1.fmi
- New version dues to SmartMet::Spine::Reactor changes

* Wed Jul 20 2022 Andris Pavēnis <andris.pavenis@fmi.fi> 22.7.20-1.fmi
- Initialization task error handling update

* Fri Jun 17 2022 Andris Pavēnis <andris.pavenis@fmi.fi> 22.6.17-1.fmi
- Add support for RHEL9. Update libpqxx to 7.7.0 (rhel8+) and fmt to 8.1.1

* Tue May 24 2022 Mika Heiskanen <mika.heiskanen@fmi.fi> - 22.5.24-1.fmi
- Repackaged due to NFmiArea ABI changes

* Mon May 16 2022 Andris Pavēnis <andris.pavenis@fmi.fi> 22.5.16-1.fmi
- Added HTTPS support

* Thu Apr 28 2022 Andris Pavenis <andris.pavenis@fmi.fi> 22.4.28-1.fmi
- Repackage due to SmartMet::Spine::Reactor ABI changes

* Thu Nov 25 2021 Mika Heiskanen <mika.heiskanen@fmi.fi> - 21.11.25-1.fmi
- Removed unnecessary empty lines from output when logrequests=true

* Tue Sep  7 2021 Andris Pavēnis <andris.pavenis@fmi.fi> 21.9.7-1.fmi
- Rebuild due to dependence changes

* Fri Jul  9 2021 Andris Pavēnis <andris.pavenis@fmi.fi> 21.7.9-1.fmi
- Try to stop gracefully on SIGINT

* Thu Jun  3 2021 Mika Heiskanen <mika.heiskanen@fmi.fi> - 21.6.3-1.fmi
- Repackaged with jemalloc 5.2

* Thu Jan 14 2021 Mika Heiskanen <mika.heiskanen@fmi.fi> - 21.1.14-1.fmi
- Repackaged smartmet to resolve debuginfo issues

* Tue Jan  5 2021 Mika Heiskanen <mika.heiskanen@fmi.fi> - 21.1.5-1.fmi
- Upgraded fmt dependency

* Wed Oct 28 2020 Andris Pavenis <andris.pavenis@fmi.fi> - 20.10.28-1.fmi
- Rebuild due to fmt upgrade

* Wed Oct 21 2020 Andris Pavenis <andris.pavenis@fmi.fi> - 20.10.21-1.fmi
- Rebuild due to part of changes missing in earlier 20.10.20-1.fmi

* Tue Oct 20 2020 Andris Pavenis <andris.pavenis@fmi.fi> - 20.10.20-1.fmi
- Rebuild due to libconfig upgrade to version 1.7.2

* Mon Oct 12 2020 Mika Heiskanen <mika.heiskanen@fmi.fi> - 20.10.12-1.fmi
- Use lambdas instead of boost::bind to avoid memory leaks
- Silenced some clang analyzer warnings

* Thu Oct  8 2020 Andris Pavenis <andris.pavenis@fmi.fi> - 20.10.8-1.fmi
- Start handling requests while engine and plugin initioalization is still ongoing
- Build update: use makefile.inc from smartmet-library-macgyver

* Wed Oct  7 2020 Mika Heiskanen <mika.heiskanen@fmi.fi> - 20.10.7-1.fmi
- Repackaged since Options ABI changed

* Wed Sep 23 2020 Mika Heiskanen <mika.heiskanen@fmi.fi> - 20.9.23-1.fmi
- Use Fmi::Exception instead of Spine::Exception

* Mon Sep 14 2020 Mika Heiskanen <mika.heiskanen@fmi.fi> - 20.9.14-1.fmi
- New option for running a script when active requests limit is broken

* Wed Sep  9 2020 Andris Pavenis <andris.pavenis@fmi.fi> - 20.9.9-1.fmi
- Ensure reactor shutdown when SIGTERM received before creating AsyncServer object

* Tue Aug 25 2020 Andris Pavenis <andris.pavenis@fmi.fi> - 20.8.25-1.fmi
- Adapt to SmartMet::Spine::Reactor changes (separate init method)

* Fri Aug 21 2020 Mika Heiskanen <mika.heiskanen@fmi.fi> - 20.8.21-1.fmi
- Upgrade to fmt 6.2

* Mon Aug 10 2020 Mika Heiskanen <mika.heiskanen@fmi.fi> - 20.8.10-1.fmi
- Repackaged since Spine::Options changed
- Allow /admin requests during high load

* Fri Jul 31 2020 Mika Heiskanen <mika.heiskanen@fmi.fi> - 20.7.31-1.fmi
- Repackaged due to libpqxx upgrade

* Sat Apr 18 2020 Mika Heiskanen <mika.heiskanen@fmi.fi> - 20.4.18-1.fmi
- Upgraded to Boost 1.69

* Thu Feb 13 2020 Mika Heiskanen <mika.heiskanen@fmi.fi> - 20.2.13-2.fmi
- Fixed dependency to be on jemalloc instead of jemalloc-debug

* Thu Feb 13 2020 Mika Heiskanen <mika.heiskanen@fmi.fi> - 20.2.13-1.fmi
- Rebuilt since Reactor object size changed

* Wed Jan 15 2020 Mika Heiskanen <mika.heiskanen@fmi.fi> - 20.1.15-1.fmi
- New command line options for throttling

* Tue Oct  1 2019 Mika Heiskanen <mika.heiskanen@fmi.fi> - 19.10.1-1.fmi
- Added option --stacktrace

* Thu Sep 26 2019 Mika Heiskanen <mika.heiskanen@fmi.fi> - 19.9.26-1.fmi
- Added support for ASAN and TSAN builds

* Tue Sep 17 2019 Mika Heiskanen <mika.heiskanen@fmi.fi> - 19.9.17-1.fmi
- Repackaged since Reactor object size changed

* Fri Aug  9 2019 Mika Heiskanen <mika.heiskanen@fmi.fi> - 19.8.9-1.fmi
- Use the system locale globally in the server for proper character conversions

* Thu Jun 20 2019 Mika Heiskanen <mika.heiskanen@fmi.fi> - 19.6.20-1.fmi
- Added smartmetd.env

* Tue Mar 19 2019 Mika Heiskanen <mika.heiskanen@fmi.fi> - 19.3.19-1.fmi
- Improved error handling if socket is already in use

* Fri Dec 14 2018 Mika Heiskanen <mika.heiskanen@fmi.fi> - 18.12.14-1.fmi
- Start server after /smartmet/data has been mounted - if it is present

* Thu Nov  8 2018 Mika Heiskanen <mika.heiskanen@fmi.fi> - 18.11.8-1.fmi
- Let admin requests pass despite a high load

* Mon Nov  5 2018 Mika Heiskanen <mika.heiskanen@fmi.fi> - 18.11.5-1.fmi
- Do not wait for queues if unable to schedule a request, return 503 instead
- Added shutdown calls for sockets about to be closed to avoid WAIT-states
- Fixed debuginfo package to include symbols
- Improved shutdown sequence to prevent segmentation faults

* Sat Sep 29 2018 Mika Heiskanen <mika.heiskanen@fmi.fi> - 18.9.29-1.fmi
- Upgraded to newer fmt

* Wed Sep 12 2018 Mika Heiskanen <mika.heiskanen@fmi.fi> - 18.9.12-1.fmi
- Added new_handler for OOM situations

* Tue Sep 11 2018 Mika Heiskanen <mika.heiskanen@fmi.fi> - 18.9.11-1.fmi
- Silenced CodeChecker warnings

* Wed Aug 22 2018 Mika Heiskanen <mika.heiskanen@fmi.fi> - 18.8.22-1.fmi
- Fixed systemd file not to be a configuration file

* Wed Aug  8 2018 Mika Heiskanen <mika.heiskanen@fmi.fi> - 18.8.8-1.fmi
- Removed several CodeChecker warnings

* Wed Aug  1 2018 Mika Heiskanen <mika.heiskanen@fmi.fi> - 18.8.1-1.fmi
- Print stack traces for async connection errors

* Mon Jul 30 2018 Mika Heiskanen <mika.heiskanen@fmi.fi> - 18.7.30-2.fmi
- Fixed the build system to detect modified files

* Mon Jul 30 2018 Mika Heiskanen <mika.heiskanen@fmi.fi> - 18.7.30-1.fmi
- Silenced CodeChecker warning by using std::move

* Wed Jul 25 2018 Mika Heiskanen <mika.heiskanen@fmi.fi> - 18.7.25-2.fmi
- Return high load HTTP response code 1234 if backend request queue is full

* Wed Jul 25 2018 Mika Heiskanen <mika.heiskanen@fmi.fi> - 18.7.25-1.fmi
- Prefer nullptr over NULL

* Wed Jun  6 2018 Mika Heiskanen <mika.heiskanen@fmi.fi> - 18.6.6-1.fmi
- Removed incorrect dependencies on devel-packages

* Tue May 15 2018 Mika Heiskanen <mika.heiskanen@fmi.fi> - 18.5.15-1.fmi
- Added option --maxrequestsize

* Mon May 14 2018 Mika Heiskanen <mika.heiskanen@fmi.fi> - 18.5.14-1.fmi
- Added handling for high load situations

* Wed May  9 2018 Mika Heiskanen <mika.heiskanen@fmi.fi> - 18.4.9-1.fmi
- Repackaged since Reactor ABI changed

* Sat Apr  7 2018 Mika Heiskanen <mika.heiskanen@fmi.fi> - 18.4.7-1.fmi
- Upgrade to boost 1.66

* Mon Aug 28 2017 Mika Heiskanen <mika.heiskanen@fmi.fi> - 17.8.28-1.fmi
- Upgrade to boost 1.65

* Sat Apr  8 2017 Mika Heiskanen <mika.heiskanen@fmi.fi> - 17.4.8-1.fmi
- Simplified error handling

* Fri Apr  7 2017 Mika Heiskanen <mika.heiskanen@fmi.fi> - 17.4.7-1.fmi
- Improved signal handling

* Wed Mar 15 2017 Mika Heiskanen <mika.heiskanen@fmi.fi> - 17.3.15-1.fmi
- Recompiled since Spine::Exception changed

* Tue Mar 14 2017 Mika Heiskanen <mika.heiskanen@fmi.fi> - 17.3.14-1.fmi
- Changed to use macgyver StringConversion.h

* Wed Jan 25 2017 Mika Heiskanen <mika.heiskanen@fmi.fi> - 17.1.25-1.fmi
- Fixed docker vs smartmet-server startup sequence

* Wed Jan 18 2017 Mika Heiskanen <mika.heiskanen@fmi.fi> - 17.1.18-1.fmi
- Upgrade from cppformat-library to fmt

* Wed Jan  4 2017 Mika Heiskanen <mika.heiskanen@fmi.fi> - 17.1.4-1.fmi
- Updated to using renamed newbase and macgyver libraries

* Mon Dec 19 2016 Mika Heiskanen <mika.heiskanen@fmi.fi> - 16.12.19-1.fmi
- Removed cache expiration headers added for load testing purposes

* Wed Nov 30 2016 Mika Heiskanen <mika.heiskanen@fmi.fi> - 16.11.30-1.fmi
- Removed installation of smartmet.conf

* Thu Nov  3 2016 Mika Heiskanen <mika.heiskanen@fmi.fi> - 16.11.1-2.fmi
- Renamed cross-section to cross_section

* Tue Nov  1 2016 Mika Heiskanen <mika.heiskanen@fmi.fi> - 16.11.1-1.fmi
- Namespace changed. Binary name changed: brainstorm -> smartmetd

* Fri Sep 30 2016 Mika Heiskanen <mika.heiskanen@fmi.fi> - 16.9.30-1.fmi
- Recompiled with a ThreadPool from macgyver which now catches also Brainstorm::Exception

* Wed Sep 28 2016 Mika Heiskanen <mika.heiskanen@fmi.fi> - 16.9.28-1.fmi
- Do not let exceptions lead to std::terminate

* Tue Sep  6 2016 Mika Heiskanen <mika.heiskanen@fmi.fi> - 16.9.6-1.fmi
- Added a new exeception handling mechanism. The idea is that the methods
- cannot let any exception passing through without a control. So, the methods
- must catch all exception and most of the cases they just throw their own
- "BrainStorm::Exception" instead. In this way get an exception hierarchy that works 
- like a stack trace. Notice that it is very easy to add additional details and
- parameters related to the exception when using BrainStorm::Exception class.
- Ignore window resize signals
- Closing the server socket after the reactor shutdown.

* Tue Aug 30 2016 Mika Heiskanen <mika.heiskanen@fmi.fi> - 16.8.23-1.fmi
- Added stack trace generation when core is dumped

* Mon Aug 15 2016 Markku Koskela <mika.heiskanen@fmi.fi> - 16.8.15-1.fmi
- Added the server pointer into the Connection class. Connection obects
- can use this pointer for checking if the shutdown is requested.
- The server shutdown() method was modified
- Deletion of the Server object and the Reactor object were moved, because they
- were deleted too early.

* Tue Jun 28 2016 Mika Heiskanen <mika.heiskanen@fmi.fi> - 16.6.28-1.fmi
- Rewrote the signal handler
- Catch bus errors

* Tue Jun 14 2016 Mika Heiskanen <mika.heiskanen@fmi.fi> - 16.6.14-1.fmi
- Full recompile release

* Mon Jun  6 2016 Mika Heiskanen <mika.heiskanen@fmi.fi> - 16.6.2-1.fmi
- Store logs into /var/log/smartmet instead of /smartmet/logs/brainstorm

* Thu Jun  2 2016 Mika Heiskanen <mika.heiskanen@fmi.fi> - 16.6.2-1.fmi
- Full recompile

* Wed Jun  1 2016 Mika Heiskanen <mika.heiskanen@fmi.fi> - 16.6.1-1.fmi
- Added graceful shutdown
- Added jemalloc profiling

* Tue May 17 2016 Tuomo Lauri <tuomo.lauri@fmi.fi> - 16.5.17-1.fmi
- Removed docker-dependency. It does not apply to frontend servers.

* Mon May  9 2016 Tuomo Lauri <tuomo.lauri@fmi.fi> - 16.5.9-1.fmi
- Disabled HTTP caching headers for testing purposes

* Wed May  4 2016 Tuomo Lauri <tuomo.lauri@fmi.fi> - 16.5.4-1.fmi
- Added docker as systemd-dependency and fixed date-header

* Wed Apr 20 2016 Tuomo Lauri <tuomo.lauri@fmi.fi> - 16.4.20-1.fmi
- Added lazy linking parameter

* Mon Jan 18 2016 Mika Heiskanen <mika.heiskanen@fmi.fi> - 16.1.18-1.fmi
- newbase API changed, full recompile

* Wed Nov 18 2015 Tuomo Lauri <tuomo.lauri@fmi.fi> - 15.11.18-1.fmi
- Recompiled just in case, Spine HTTP API changed

* Tue Nov 10 2015 Mika Heiskanen <mika.heiskanen@fmi.fi> - 15.11.10-1.fmi
- Avoid string streams to avoid global std::locale locks

* Tue Aug 25 2015 Mika Heiskanen <mika.heiskanen@fmi.fi> - 15.8.25-1.fmi
- Use unique_ptr instead of shared_ptr when possible for speed

* Tue Aug 18 2015 Mika Heiskanen <mika.heiskanen@fmi.fi> - 15.8.18-1.fmi
- Recompile forced by HTTP API changes

* Mon Aug 17 2015 Mika Heiskanen <mika.heiskanen@fmi.fi> - 15.8.17-1.fmi
- Use -fno-omit-frame-pointer to improve perf use

* Tue Apr 21 2015 Tuomo Lauri <tuomo.lauri@fmi.fi> - 15.4.21-1.fmi
- Fixed problems with logrotation

* Thu Apr  9 2015 Mika Heiskanen <mika.heiskanen@fmi.fi> - 15.4.9-2.fmi
- Fixed brainstorm to start only once mounts are final (in multi-user mode)

* Thu Apr  9 2015 Mika Heiskanen <mika.heiskanen@fmi.fi> - 15.4.9-1.fmi
- newbase API changed

* Wed Apr  8 2015 Mika Heiskanen <mika.heiskanen@fmi.fi> - 15.4.8-1.fmi
- Dynamic linking of smartmet libraries

* Tue Mar 10 2015 Tuomo Lauri <tuomo.lauri@fmi.fi> - 15.3.10-1.fmi
- Rebuild agains the new spine

* Mon Feb 16 2015 Tuomo Lauri <tuomo.lauri@fmi.fi> - 15.2.16-1.fmi
- Added LimitCORE directive to brainstorm.service to enable coredumps

* Wed Jan 28 2015 Tuomo Lauri <tuomo.lauri@fmi.fi> - 15.1.28-1.fmi
- Migrated from init to systemd

* Wed Jan  7 2015 Mika Heiskanen <mika.heiskanen@fmi.fi> - 15.1.7-1.fmi
- Recompiled

* Thu Dec 18 2014 Mika Heiskanen <mika.heiskanen@fmi.fi> - 14.12.18-1.fmi
- Recompiled due to spine API changes

* Tue Oct  7 2014 Tuomo Lauri <tuomo.lauri@fmi.fi> - 14.10.7-1.fmi
- Failed bind of listening socket no longer causes uncaught exception

* Mon Jun 30 2014 Mika Heiskanen <mika.heiskanen@fmi.fi> - 14.6.30-1.fmi
- Recompiled due to spine API changes

* Wed May 14 2014 Mika Heiskanen <mika.heiskanen@fmi.fi> - 14.5.14-1.fmi
- Use shared macgyver and locus libraries

* Tue May  6 2014 Mika Heiskanen <mika.heiskanen@fmi.fi> - 14.5.7-1.fmi
- Timeparser hotfix

* Fri May  2 2014 Mika Heiskanen <mika.heiskanen@fmi.fi> - 14.5.2-1.fmi
- Removed /smartmet/logs/brainstorm/access_logs, replaced by a post-section mkdir

* Mon Apr 28 2014 Mika Heiskanen <mika.heiskanen@fmi.fi> - 14.4.28-1.fmi
- Full recompile of all packages due to large API changes

* Wed Apr 16 2014 Tuomo Lauri <tuomo.lauri@fmi.fi> - 14.4.16-1.fmi
- Recompile due to the new logging feature

* Wed Mar 19 2014 Mikko Visa <mikko.visa@fmi.fi> - 14.3.19-1.fmi
- Now returning 404 Not Found status if handler is not found

* Mon Jan 13 2014 Santeri Oksman <santeri.oksman@fmi.fi> - 14.1.13-1.fmi
- Now sending Brainstorm headers also when request fails
- Updated to use the simplified HTTP API

* Tue Nov  5 2013 Tuomo Lauri <tuomo.lauri@fmi.fi> - 13.11.5-5.fmi
- Removed client connection status sniffing due to leaking sockets

* Tue Nov  5 2013 Tuomo Lauri <tuomo.lauri@fmi.fi> - 13.11.5-4.fmi
- Now reporting which client disconnected prematurely only in the backend case

* Tue Nov  5 2013 Tuomo Lauri <tuomo.lauri@fmi.fi> - 13.11.5-3.fmi
- Now reporting which client disconnected prematurely

* Tue Nov  5 2013 Tuomo Lauri <tuomo.lauri@fmi.fi> - 13.11.5-2.fmi
- Hotfixed segfault issue when handling frontend requests

* Tue Nov  5 2013 Mika Heiskanen <mika.heiskanen@fmi.fi> - 13.11.5-1.fmi
- Server no longer calls the plugin handler if client has disconnected while in queue
- Added process status dumping script for debugging purposes
- Added colour to the lauch message to spot it more easily

* Wed Oct 9 2013 Tuomo Lauri     <tuomo.lauri@fmi.fi>    - 13.10.9-1.fmi
- Rebuilt against the new Spine
- Removed threaded server type as unused
- Built against the new Spine

* Wed Sep 18 2013 Tuomo Lauri    <tuomo.lauri@fmi.fi>    - 13.9.18-1.fmi
- Streamer content calls can now be rescheduled for later if needed

* Mon Sep  9 2013 Mika Heiskanen <mika.heiskanen@fmi.fi> - 13.9.9-1.fmi
- Rewrote signal handling to properly block threads from handling signals

* Thu Aug 15 2013 Tuomo Lauri    <tuomo.lauri@fmi.fi>    - 13.8.15-1.fmi
- Added callback messaging with Reactor to Connection classes

* Thu Jul 25 2013 Mika Heiskanen <mika.heiskanen@fmi.fi> - 13.7.25-1.fmi
- Linked with jemalloc instead of tcmalloc, tests show it is more efficient

* Wed Jul 24 2013 Mika Heiskanen <mika.heiskanen@fmi.fi> - 13.7.24-1.fmi
- Linked with tcmalloc to improve efficiency

* Tue Jul 23 2013 Mika Heiskanen <mika.heiskanen@fmi.fi> - 13.7.23-1.fmi
- Recompiled due to thread safety fixes in newbase & macgyver

* Wed Jul  3 2013 mheiskan <mika.heiskanen@fmi.fi> - 13.7.3-1.fmi
- Update to boost 1.54
- Fixed option parsing

* Mon Jun 17 2013 lauri    <tuomo.lauri@fmi.fi>    - 13.6.17-1.fmi
- Fixed broken --logrequests - option

* Fri Jun  7 2013 lauri    <tuomo.lauri@fmi.fi>    - 13.6.7-1.fmi
- More verbose output in case of abnormal connection terminations

* Wed May 22 2013 tervo    <roope.tervo@fmi.fi>    - 13.5.22-1.fmi
- More gracefull shutdown
- Better error reporting
- Now reporting explicitly when server queue is full

* Wed May 15 2013 lauri    <tuomo.lauri@fmi.fi>    - 13.5.15-1.fmi
- Modifications to conform with the new Spine

* Tue Apr 30 2013 lauri    <tuomo.lauri@fmi.fi>    - 13.4.30-1.fmi
- Slightly better error reporting when something is wrong with the client socket

* Wed Apr 24 2013 lauri    <tuomo.lauri@fmi.fi>    - 13.4.24-1.fmi
- Fixed bug when obtaining IP address from an already closed remote endpoint

* Mon Apr 22 2013 mheiskan <mika.heiskanen@fmi.fi> - 13.4.22-1.fmi
- New Brainstorm API release

* Wed Apr 17 2013 tervo <roope.tervo@fmi.fi>    - 13.4.17-1.fmi
- Added ulimit -n 999999 to brainstormloop

* Tue Apr 16 2013 lauri <tuomo.lauri@fmi.fi>    - 13.4.16-1.fmi
- X-Forwarded-For - header now affects the reported client ip

* Fri Apr 12 2013 lauri <tuomo.lauri@fmi.fi>    - 13.4.12-1.fmi
- Built against the new Spine release

* Wed Apr  3 2013 lauri   <tuomo.lauri@fmi.fi>    - 13.4.3-1.fmi
- Changed socket thread insertion sleep from 100 to 10 ms
- Increased number of socket threads to 6

* Wed Mar 20 2013 lauri   <tuomo.lauri@fmi.fi>    - 13.3.20-1.fmi
- Removed incoming IP reporting from server

* Wed Mar  6 2013 lauri   <tuomo.lauri@fmi.fi>     - 13.3.6-1.fmi
- Fixed bug in Date-header string

* Mon Mar  4 2013 lauri   <tuomo.lauri@fmi.fi>     - 13.3.4-1.fmi
- Server now automatically sets Date-header for all responses

* Thu Feb 28 2013 lauri   <tuomo.lauri@fmi.fi>     - 13.2.28-1.fmi
- Added LC_CTYPE environment variable to brainstormloop

* Fri Feb 15 2013 lauri   <tuomo.lauri@fmi.fi>     - 13.2.15-1.fmi
- Fixed EOF-related bug in AsyncConnection
- Removed strand from AsyncConnection as unnecessary

* Wed Feb 6  2013 lauri   <tuomo.lauri@fmi.fi>     - 13.2.6-1.fmi
- Switch to Synapse HTTP Server

* Wed Nov  7 2012 mheiskan <mika.heiskanen@fmi.fi> - 12.11.7-1.fmi
- Upgrade to boost 1.52
- Refactored common parts into spine library
- Using dynamic linking for brainstorm-spine library

* Fri Oct 19 2012 lauri    <tuomo.lauri@fmi.fi>    - 12.10.19-2.el6.fmi
- Added startup logging status config option. Defaults to true

* Fri Oct 19 2012 lauri    <tuomo.lauri@fmi.fi>    - 12.10.19-1.el6.fmi
- Added logging status reporting to ContentEngine

* Fri Oct 12 2012 lauri    <tuomo.lauri@fmi.fi>    - 12.10.12-1.el6.fmi
- Added last minute request tracking to ContentEngine

* Mon Sep 24 2012 mheiskan <mika.heiskanen@fmi.fi> - 12.9.24-1.el6.fmi
- Always add a Vary header with value Accept-Encoding

* Wed Aug 15 2012 lauri    <tuomo.lauri@fmi.fi>    - 12.8.15-1.el6.fmi
- Added optional request logging functionality to ContentEngine

* Mon Jul 23 2012 mheiskan <mika.heiskanen@fmi.fi> - 12.7.23-1.el6.fmi
- Added ApparentTemperature to common

* Mon Jul  9 2012 mheiskan <mika.heiskanen@fmi.fi> - 12.7.9-3.el6.fmi
- Improved diagnostics

* Mon Jul  9 2012 mheiskan <mika.heiskanen@fmi.fi> - 12.7.9-2.el6.fmi
- Fixed Reactor to be a global which is initialized only once

* Mon Jul  9 2012 mheiskan <mika.heiskanen@fmi.fi> - 12.7.9-1.el6.fmi
- Fixed ContentEngine to use a mutex

* Thu Jul  5 2012 mheiskan <mika.heiskanen@fmi.fi> - 12.7.5-1.el6.fmi
- Migration to boost 1.50

* Tue Jun 26 2012 mheiskan <mika.heiskanen@fmi.fi> - 12.6.26-1.el6.fmi
- Recompiled with latest brainstorm-common

* Tue Jun 19 2012 lauri    <tuomo.lauri@fmi.fi>    - 12.6.19-1.el6.fmi
- New API where Reactor is explicitly given to plugins
- Removed Dataengine as unused
- Added virtual handler function to BrainStormPlugin

* Wed Jun  6 2012 mheiskan <mika.heiskanen@fmi.fi> - 12.6.6-1.el6.fmi
- Added creation of static devel library for regression tests

* Wed Apr  4 2012 mheiskan <mika.heiskanen@fmi.fi> - 12.4.4-1.el6.fmi
- common lib changed

* Mon Apr  2 2012 mheiskan <mika.heiskanen@fmi.fi> - 12.4.2-1.el5.fmi
- macgyver change forced recompile

* Sat Mar 31 2012 mheiskan <mika.heiskanen@fmi.fi> - 12.3.31-1.el5.fmi
- Upgraded to boost 1.49
- Upgraded to newbase without NFmiRawData locking

* Thu Dec 29 2011 mheiskan <mika.heiskanen@fmi.fi> - 11.12.29-1.el5.fmi
- Added support for gzip compression

* Mon Dec 12 2011 mheiskan <mika.heiskanen@fmi.fi> - 11.12.21-1.el6.fmi
- New release since common changed significantly

* Tue Aug 16 2011 mheiskan <mika.heiskanen@fmi.fi> - 11.8.16-1.el5.fmi
- Upgrade to boost 1.47

* Tue Apr 26 2011 mheiskan <mika.heiskanen@fmi.fi> - 11.4.26-1.el5.fmi
- Added ulimit -n 2048 to the init.d script (doubles the default value)

* Fri Mar 25 2011 mheiskan <mika.heiskanen@fmi.fi> - 11.3.25-2.el5.fmi
- Fixed daemon startup
- Fixed shutdown to use -HUP signal

* Thu Mar 24 2011 mheiskan <mika.heiskanen@fmi.fi> - 11.3.24-1.el5.fmi
- Upgrade to boost 1.46

* Mon Feb 28 2011 mheiskan <mika.heiskanen@fmi.fi> - 11.2.28-1.el5.fmi
- Improved logging features

* Mon Feb 14 2011 mheiskan <mika.heiskanen@fmi.fi> - 11.2.14-1.el5.fmi
- Added mysql_library_init call for thread safety

* Thu Oct 28 2010 mheiskan <mika.heiskanen@fmi.fi> - 10.10.28-1.el5.fmi
- Added autocomplete regression tests

* Tue Sep 14 2010 mheiskan <mika.heiskanen@fmi.fi> - 10.9.14-1.el5.fmi
- Upgrade to boost 1.44

* Mon Jul  5 2010 mheiskan <mika.heiskanen@fmi.fi> - 10.7.5-1.el5.fmi
- Removed newbase linkage as unnecessary

* Tue May 11 2010 mheiskan <mika.heiskanen@fmi.fi> - 10.5.11-2.el5.fmi
- tapsa contained old boost 1.33 and 1.36 which messed up dependencies, fixed to use 1.41

* Tue May 11 2010 mheiskan <mika.heiskanen@fmi.fi> - 10.5.11-1.el5.fmi
- Release for RHEL 5.5

* Thu Apr 22 2010 westerba <antti.westerberg@fmi.fi> - 10.4.22-1.el5.fmi
- Bug fixes

* Thu Apr  8 2010 westerba <antti.westerberg@fmi.fi> - 10.4.8-1.el5.fmi
- New main loop now starts the server in a separate thread and goes into loop

* Tue Mar 23 2010 mheiskan <mika.heiskanen@fmi.fi> - 10.3.23-1.el5.fmi
- Updates to signal handling

* Fri Feb 12 2010 mheiskan <mika.heiskanen@fmi.fi> - 10.2.12-1.el5.fmi
- Log file will show the host name

* Fri Jan 15 2010 mheiskan <mika.heiskanen@fmi.fi> - 10.1.15-1.el5.fmi
- Upgrade to boost 1.41

* Fri Jan  1 2010 westerba <antti.westerberg@fmi.fi> - 10.1.7-1.el5.fmi
- setuid/setgid implemented. Configuration and command line options parsing.

* Tue Aug 11 2009 mheiskan <mika.heiskanen@fmi.fi> - 9.8.11-2.el5.fmi
- SIGPIPE no longer crashes the program

* Tue Aug 11 2009 mheiskan <mika.heiskanen@fmi.fi> - 9.8.11-1.el5.fmi
- Added signal handling

* Tue Jul 14 2009 mheiskan <mika.heiskanen@fmi.fi> - 9.7.14-1.el5.fmi
- Upgrade to boost 1.39

* Thu Jun 11 2009 westerba <antti.westerberg@fmi.fi> - 9.6.11-1.el5.fmi
- Build against new spserver

* Wed May 27 2009 westerba <antti.westerberg@fmi.fi> - 9.5.27-1.el5.fmi
- Full Brainstorm recompile release  

* Wed Mar 25 2009 mheiskan <mika.heiskanen@fmi.fi> - 9.3.25-1.el5.fmi
- Full Brainstorm recompile release

* Fri Dec 19 2008 mheiskan <mika.heiskanen@fmi.fi> - 8.12.19-1.el5.fmi
- common library update forced recompile

* Fri Dec 12 2008 mheiskan <mika.heiskanen@fmi.fi> - 8.12.12-1.el5.fmi
- Prevent server from hanging for invalid URIs

* Wed Nov 19 2008 westerba <antti.westerberg@fmi.fi> - 8.10.1-1.el5.fmi
- Using new spserver and new API interface. Not backwards compatible.

* Wed Oct 01 2008 westerba <antti.westerberg@fmi.fi> - 8.10.1-1.el5.fmi
- Removed library from the build. Nothing should link against the server.

* Thu Jul 31 2008 westerba <antti.westerberg@fmi.fi> - 8.7.31-1.el5.fmi
- Single-binary platform merge known as BrainStorm core

* Wed Jun 11 2008 westerba <antti.westerberg@fmi.fi> - 8.6.11-1.el5.fmi
- Numerous new improvements: frontend, backend and develop packages

* Mon Apr 14 2008 mheiskan <mika.heiskanen@fmi.fi> - 8.4.14-1.el5.fmi
- Numerous improvements

* Fri Nov 16 2007 mheiskan <mika.heiskanen@fmi.fi> - 1.0.1-1.el5.fmi
- Initial build
