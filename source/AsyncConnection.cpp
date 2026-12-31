//===================================
/*
 * Definition of the class Connection
 */
//===================================
#include "AsyncConnection.h"
#include "AsyncServer.h"
#include "Server.h"
#include "Utility.h"
#include <boost/algorithm/string/predicate.hpp>
#include <boost/asio/ssl.hpp>
#include <fmt/format.h>
#include <macgyver/Cancellation.h>
#include <macgyver/Exception.h>
#include <macgyver/StringConversion.h>
#include <spine/Convenience.h>
#include <spine/HandlerView.h>
#include <spine/IPFilter.h>
#include <spine/Options.h>
#include <spine/Reactor.h>
#include <spine/RequestWatcher.h>
#include <spine/Thread.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <exception>
#include <iostream>
#include <optional>
#include <poll.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace SmartMet
{
namespace Server
{
namespace
{
// Status codes whose responses are defined to carry no message body. Their
// framing comes from the status code, not from a header, so no body and no
// Content-Length may be sent - a client stops reading at the end of the header
// section and would take anything after it for the next response.
//
// Spine's Status enumerators are the numeric codes themselves, except for the
// two local ones (high_load, shutdown) which are far outside these ranges.
bool statusHasNoBody(SmartMet::Spine::HTTP::Status status)
{
  const int code = static_cast<int>(status);
  return (code >= 100 && code < 200) || code == 204 || code == 304;
}

// Whether the client has closed the connection. POLLRDHUP notices the close also behind
// data not yet read, such as a pipelined request or a TLS close_notify alert, and nothing
// is consumed from the socket.
bool clientHasDisconnected(int theSocket)
{
  struct pollfd pfd{};
  pfd.fd = theSocket;
  pfd.events = POLLRDHUP;
  if (::poll(&pfd, 1, 0) <= 0)
    return false;
  return (pfd.revents & (POLLRDHUP | POLLHUP | POLLERR | POLLNVAL)) != 0;
}

#ifndef NDEBUG
// Debugging output of an incoming request
void print_request(const SmartMet::Spine::HTTP::Request& theRequest)
{
  std::cout << "Incoming request from " << theRequest.getClientIP() << '\n';
  std::cout << "Method: " << theRequest.getMethodString() << '\n';
  std::cout << "URI: " << theRequest.getURI() << '\n';
  std::cout << "Query string: " << theRequest.getQueryString() << '\n';
  std::cout << "Headers: \n";
  auto hmappi = theRequest.getHeaders();
  for (const auto& header : hmappi)
  {
    std::cout << header.first << " : " << header.second << '\n';
  }

  std::cout << "Parsed parameters: \n";
  auto mappi = theRequest.getParameterMap();
  for (const auto& elem : mappi)
  {
    std::cout << elem.first << " : " << elem.second << '\n';
  }
  std::cout << "Content: \"" << theRequest.getContent() << "\"\n\n";
}
#endif
}  // namespace

AsyncConnection::AsyncConnection(Private /*unused*/,
                                 AsyncServer* serverInstance,
                                 bool sslEnabled,
                                 boost::asio::ssl::context& sslContext,
                                 bool canGzipResponse,
                                 std::size_t compressLimit,
                                 std::size_t maxRequestSize,
                                 long timeout,
                                 bool dumpRequests,
                                 boost::asio::io_context& io_service,
                                 SmartMet::Spine::Reactor& theReactor,
                                 ThreadPoolType& adminExecutor,
                                 ThreadPoolType& slowExecutor,
                                 ThreadPoolType& fastExecutor)
    : Connection(serverInstance,
                 sslEnabled,
                 sslContext,
                 canGzipResponse,
                 compressLimit,
                 maxRequestSize,
                 timeout,
                 dumpRequests,
                 io_service,
                 theReactor,
                 adminExecutor,
                 slowExecutor,
                 fastExecutor),
      itsSentBytes(0)
{
}

AsyncConnection::ConnectionPtr AsyncConnection::create(AsyncServer* serverInstance,
                                                       bool sslEnabled,
                                                       boost::asio::ssl::context& sslContext,
                                                       bool canGzipResponse,
                                                       std::size_t compressLimit,
                                                       std::size_t maxRequestSize,
                                                       long timeout,
                                                       bool dumpRequests,
                                                       boost::asio::io_context& io_service,
                                                       SmartMet::Spine::Reactor& theReactor,
                                                       ThreadPoolType& adminExecutor,
                                                       ThreadPoolType& slowExecutor,
                                                       ThreadPoolType& fastExecutor)
{
  return std::make_shared<AsyncConnection>(Private(),
                                           serverInstance,
                                           sslEnabled,
                                           sslContext,
                                           canGzipResponse,
                                           compressLimit,
                                           maxRequestSize,
                                           timeout,
                                           dumpRequests,
                                           io_service,
                                           theReactor,
                                           adminExecutor,
                                           slowExecutor,
                                           fastExecutor);
}

// Initiate graceful Connection closure after the reply is written (connection is destructing)
AsyncConnection::~AsyncConnection()
{
  if (!hasTimedOut)
  {
    closeSocket();
  }
}

// Shut the socket down in both directions and close it. The errors are ignored
// on purpose: the peer may already be gone (ENOTCONN), and nothing more can be
// done with a socket that is being discarded anyway.
void AsyncConnection::closeSocket()
{
  boost::system::error_code ignored;
  std::ignore = socket().shutdown(boost::asio::ip::tcp::socket::shutdown_both, ignored);
  std::ignore = socket().close(ignored);
}

// Arm (or re-arm) the connection timeout timer. The generation stamp ties the
// wait to this particular arming: handleTimer ignores a firing whose stamp no
// longer matches. Without it, a firing dequeued on one io thread at the same
// moment as another thread re-arms or cancels the timer would still run and
// inject a spurious 408 into - and then close - a healthy connection.
void AsyncConnection::armTimer(long theSeconds)
{
  SmartMet::Spine::WriteLock lock(itsMutex);
  const std::uint64_t generation = ++itsTimerGeneration;
  itsTimeoutTimer->expires_after(std::chrono::seconds(theSeconds));
  itsTimeoutTimer->async_wait(
      [me = shared_from_this(), generation](const boost::system::error_code& err)
      { me->handleTimer(err, generation); });
}

void AsyncConnection::handleTimer(const boost::system::error_code& err, std::uint64_t theGeneration)
{
  try
  {
    if (err == boost::asio::error::operation_aborted)
      return;

    // Wait for a read handler in progress: it would otherwise be building a response to the
    // same socket at the same time. If it handed the request on, the generation has changed.
    std::lock_guard<std::mutex> handlerLock(itsHandlerMutex);
    SmartMet::Spine::WriteLock lock(itsMutex);

    if (theGeneration != itsTimerGeneration)
      return;  // A stale firing that lost the race against a cancel or re-arm

    hasTimedOut = true;

    if (itsEncryptionEnabled && !itsHandshakeDone)
    {
      // Nothing can be sent before the handshake is complete: writing a reply would block
      // this io thread until the client continues the handshake.
      closeSocket();
      return;
    }

    if (itsIdle)
    {
      // The keep-alive timeout of an idle persistent connection expired before the
      // next request line arrived. A server may close a persistent connection at any
      // time (RFC 9112 9.6), and it must do so silently here: the client may be
      // writing a request at this very moment, in which case an unsolicited 408 would
      // arrive in the middle of a request it still expects an answer to.
      closeSocket();
      return;
    }

    // A request was being read (or is the first one on this connection) and did not
    // arrive in time. Report it and close.
    itsKeepAlive = false;
    sendStockReply(SmartMet::Spine::HTTP::Status::request_timeout);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void AsyncConnection::startRead()
{
  try
  {
    auto handler = [me = shared_from_this()](const boost::system::error_code& err,
                                             std::size_t bytes_transferred)
    { me->handleRead(err, bytes_transferred); };

    if (itsEncryptionEnabled)
      itsSocket.async_read_some(boost::asio::buffer(itsSocketBuffer), handler);
    else
      socket().async_read_some(boost::asio::buffer(itsSocketBuffer), handler);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// Start a new connection

void AsyncConnection::start()
{
  try
  {
    // The connection has been accepted, so it now occupies a slot against the
    // server's connection limit until it is destroyed.
    registerConnection();

    // Send what we write when we write it.
    //
    // A response is not one write: the header section goes out first, then the
    // content, and a streamed response goes out in as many pieces as it arrives
    // in. With Nagle's algorithm on, the second small piece is held back until
    // the client acknowledges the first, and the client's delayed ACK does not
    // arrive for tens of milliseconds - 40 ms on Linux. So a small response costs
    // 40 ms of doing nothing.
    //
    // This never showed while every response was followed by a close, because the
    // FIN pushes whatever is pending out with it. Persistent connections removed
    // that accident, and a proxied 1 kB response through the frontend went from
    // 0.4 ms to 43 ms. Servers that write whole messages have no use for Nagle;
    // this is what nginx and friends do by default too.
    boost::system::error_code ec;
    if (socket().set_option(boost::asio::ip::tcp::no_delay(true), ec))
      std::cerr << Spine::log_time_str()
                << " Server info: failed to disable Nagle's algorithm: " << ec.message() << '\n';

    // Start the timeout timer

    itsTimeoutTimer = std::make_unique<DeadlineTimer>(itsIoService);
    armTimer(itsTimeout);

    if (itsEncryptionEnabled)
    {
      // Begin the handshake process
      itsSocket.async_handshake(boost::asio::ssl::stream_base::server,
                                [me = shared_from_this()](const boost::system::error_code& err)
                                { me->handleHandshake(err); });
    }
    else
    {
      // Begin the reading process
      startRead();
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void AsyncConnection::handleHandshake(const boost::system::error_code& error)
{
  // Never at the same time as the timeout handler, see itsHandlerMutex. The timeout handler
  // closes the socket of an unfinished handshake, which ends the handshake with an error and
  // brings another io thread here while the first one is still closing the socket. A socket
  // is not to be closed by two threads at once: the server crashed in
  // epoll_reactor::deregister_descriptor.
  std::lock_guard<std::mutex> handlerLock(itsHandlerMutex);

  // The timeout handler has closed the socket, the connection is not to be used
  if (hasTimedOut)
    return;

  if (!error)
  {
    // Handshake is ok. Start socket reading
    itsHandshakeDone = true;
    startRead();
  }
  else
  {
    // printf("HANDSHAKE ERROR\n");
    // std::cout << error << "\n";

    // Handshake error. Closing the connection.
    closeSocket();
  }
}

void AsyncConnection::handleRead(const boost::system::error_code& e, std::size_t bytes_transferred)
{
  try
  {
    // Never at the same time as the timeout handler, see itsHandlerMutex
    std::lock_guard<std::mutex> handlerLock(itsHandlerMutex);

    // The timeout expired while the data was on its way to this handler: the timeout handler
    // has answered the client or closed the socket, and the connection is not to be used.
    if (!e && hasTimedOut)
      return;

    if (itsServer->isShutdownRequested())
    {
      sendStockReply(SmartMet::Spine::HTTP::Status::shutdown);
      return;
    }

    // Initialize the connection status.
    itsFinalStatus = e;

    if (!e)
    {
      if (itsIdle.exchange(false) && !hasTimedOut)
      {
        // First bytes of the next request on a persistent connection. Swap the timer
        // from the keep-alive idle timeout back to the request read timeout, so that a
        // client on a slow uplink gets the same time to deliver a request as it would
        // on a fresh connection - and so that an expiry from here on is reported as a
        // request timeout instead of quietly dropping the socket.
        armTimer(itsTimeout);
      }

      itsReceivedBytes += bytes_transferred;

      if (itsMaxRequestSize > 0 && itsReceivedBytes > itsMaxRequestSize)
      {
        // Request is larger than the incoming buffer size.
        reportError("413 Entity too large");
        rejectRequest(SmartMet::Spine::HTTP::Status::request_entity_too_large);
        return;
      }

      // Copy incoming buffer into the received data buffer
      itsBuffer.append(itsSocketBuffer.data(), bytes_transferred);

      // std::cout << itsBuffer << "\n";

      // Bound the header section before parsing, so that the verdict depends
      // only on its size and never on how the bytes happened to be split into
      // socket reads.
      if (headerSectionTooLarge())
      {
        const auto requestLine =
            itsBuffer.substr(0, std::min<std::size_t>(itsBuffer.find('\r'), 200));
        reportError(fmt::format("431 Request header fields too large (limit {} bytes): {}",
                                itsMaxHeaderSize,
                                requestLine));
        itsKeepAlive = false;
        rejectRequest(SmartMet::Spine::HTTP::Status::request_header_fields_too_large);
        return;
      }

      // Try to parse the incoming message. The reader reads exactly one
      // message and says how much of the buffer it took, so anything a
      // pipelining client sent after it stays put for the next round instead of
      // being swallowed into this request's body.
      auto parsedRequest = itsRequestReader.read(itsBuffer);

      if (parsedRequest.status == SmartMet::Spine::HTTP::ParsingStatus::COMPLETE)
      {
        // Successfully parsed the request, set connection request
        itsRequest = std::move(parsedRequest.request);

        // Drop the bytes this message occupied; what is left belongs to the
        // next request and is carried over by finishResponse().
        itsBuffer.erase(0, parsedRequest.consumed);
        itsReceivedBytes = itsBuffer.size();

        handleParsedRequest();
      }
      else if (parsedRequest.status == SmartMet::Spine::HTTP::ParsingStatus::FAILED)
      {
        // Failed parse, something (fundamentally) wrong with the request
        rejectRequest(SmartMet::Spine::HTTP::Status::bad_request);
      }
      else
        handleIncompleteRequest();
    }
    else
      handleReadError(e);
  }
  catch (...)
  {
    Fmi::Exception ex(BCP, "Operation failed! AsyncConnection::handleRead aborted", nullptr);
    std::cerr << ex.getStackTrace();
    // std::cerr << "Operation failed! AsyncConnection::handleRead aborted\n";
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Process a completely parsed request
 */
// ----------------------------------------------------------------------

void AsyncConnection::handleParsedRequest()
{
  if (!resolveClientIP())
    return;

#ifndef NDEBUG
  print_request(*itsRequest);
#endif

  ++itsRequestCount;

  // Answer in the client's own HTTP version and negotiate the persistence of
  // the connection for this request/response cycle.
  itsResponseVersion = negotiateVersion(itsRequest->getVersion());
  itsKeepAlive = evaluateKeepAlive();

  // RFC 9112 3.2: an HTTP/1.1 request without a Host header cannot be
  // routed to a target resource and must be rejected. The check lives here
  // rather than in the parser because HTTP/1.0 requests legitimately have
  // no Host. The connection is closed: a client that gets this wrong is
  // not one whose framing should be trusted for a second request.
  if (itsResponseVersion == "1.1" && !itsRequest->getHeader("Host"))
  {
    reportError("400 Missing Host header on an HTTP/1.1 request");
    itsKeepAlive = false;
    rejectRequest(SmartMet::Spine::HTTP::Status::bad_request);
    return;
  }

  // Must come after the keep-alive negotiation, which reads Connection
  stripHopByHopHeaders();

  // RFC 9110 9.3.2: the response to HEAD is the response to GET with the
  // content left out. The plugins do not know the method - several answer
  // only GET and POST and would reject it - so the request is handed on as
  // a GET and the body is dropped when the reply is written. The original
  // method is passed in the internal X-SmartMet-Original-Method header so
  // that the per-handler access log can report HEAD. The header is never
  // accepted from the client.
  itsRequest->removeHeader("X-SmartMet-Original-Method");
  itsHeadRequest = (itsRequest->getMethod() == SmartMet::Spine::HTTP::RequestMethod::HEAD);
  if (itsHeadRequest)
  {
    itsRequest->setMethod(SmartMet::Spine::HTTP::RequestMethod::GET);
    itsRequest->setHeader("X-SmartMet-Original-Method", "HEAD");
  }

  // Check whether we have 'OPTIONS' request
  if (itsRequest->getMethodString() == "OPTIONS" && itsRequest->getResource() == "*")
  {
    *itsResponse = SmartMet::Spine::HTTP::Response::stockOptionsResponse();
    setServerHeaders();
    sendSimpleReply();
    return;
  }

  // Determine where to put the handler function
  auto* handlerView = itsReactor.getHandlerView(*itsRequest);
  if (!handlerView)
  {
    // Couldn't find handler for the request
    sendStockReply(SmartMet::Spine::HTTP::Status::not_found);
    return;
  }

  itsAdminQuery = (!handlerView->isCatchNoMatch() && handlerView->isAdminQuery(*itsRequest) &&
                   itsAdminExecutor.getPoolSize() > 0);

  // Handle high load situations
  if (!itsAdminQuery && itsReactor.isLoadHigh())
  {
    std::cout << Spine::log_time_str() << " Too many active requests, reporting high load\n";
    rejectRequest(SmartMet::Spine::HTTP::Status::high_load);
    // The requests keeping a backend busy are printed, but only every now and then
    if (!handlerView->isCatchNoMatch())
      itsReactor.reportActiveRequests("Too many active requests, reporting high load");
    return;
  }

  scheduleRequest(handlerView);
}

// ----------------------------------------------------------------------
/*!
 * \brief Set the client IP of the parsed request, returns false on failure
 */
// ----------------------------------------------------------------------

bool AsyncConnection::resolveClientIP()
{
  // Set client ip. The real socket peer address is taken first; an
  // X-Forwarded-For header is believed only when that peer is a configured
  // trusted reverse proxy, and then the right-most untrusted hop in it is the
  // client (Spine::IPFilter::resolveClientIP). Otherwise any client could
  // spoof its source IP by sending X-Forwarded-For and thereby defeat the
  // admin and plugin IP filters (and impersonate other clients in the
  // request logs).
  std::string peerIP;
  try
  {
    peerIP = socket().remote_endpoint().address().to_string();
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    reportError(std::string("Failed to obtain remote endpoint IP address:\n") + exception.what());
    return false;
  }

  if (itsServer != nullptr)
    itsRequest->setClientIP(SmartMet::Spine::IPFilter::resolveClientIP(
        peerIP, itsRequest->getHeader("X-Forwarded-For"), itsServer->getTrustedProxies()));
  else
    itsRequest->setClientIP(peerIP);
  return true;
}

// ----------------------------------------------------------------------
/*!
 * \brief Schedule the parsed request to the proper executor
 */
// ----------------------------------------------------------------------

void AsyncConnection::scheduleRequest(SmartMet::Spine::HandlerView* handlerView)
{
  bool scheduled = false;

  // Handle frontends and backends separately

  if (handlerView->isCatchNoMatch())
  {
    // frontend always uses the fast executor
    itsQueryIsFast = true;
    itsAdminQuery = false;
    scheduled = itsFastExecutor.schedule([me = shared_from_this(), handlerView]()
                                         { me->handleCompletedRead(*handlerView); });

    if (!scheduled)
    {
      // Task queue was full, send busy response
      rejectRequest(SmartMet::Spine::HTTP::Status::service_unavailable);
      reportInfo("Frontend request queue was full");
    }
  }

  else
  {
    // backend

    itsQueryIsFast = (itsSlowExecutor.getPoolSize() == 0 || handlerView->queryIsFast(*itsRequest));

    if (itsAdminQuery)
    {
      scheduled = itsAdminExecutor.schedule([me = shared_from_this(), handlerView]()
                                            { me->handleCompletedRead(*handlerView); });
    }
    else if (itsQueryIsFast)
    {
      scheduled = itsFastExecutor.schedule([me = shared_from_this(), handlerView]()
                                           { me->handleCompletedRead(*handlerView); });
    }
    else
    {
      scheduled = itsSlowExecutor.schedule([me = shared_from_this(), handlerView]()
                                           { me->handleCompletedRead(*handlerView); });
    }

    if (!scheduled)
    {
      // Task queue was full, send high load response to frontend
      rejectRequest(SmartMet::Spine::HTTP::Status::high_load);
      reportInfo("Backend request queue was full, returning high load notification");
      // The requests keeping the backend busy are printed, but only every now and then
      const char* pool = (itsAdminQuery ? "admin" : (itsQueryIsFast ? "fast" : "slow"));
      itsReactor.reportActiveRequests(std::string("Backend ") + pool +
                                      " request queue was full, reporting high load");
    }
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Test whether the header section of the buffered request is too large
 *
 * The header section runs from the request line to the blank line ending the
 * headers, both included. It fits if that blank line ends within the first
 * maxheadersize bytes. If it does not and more than that has been received,
 * the section is too large whether or not its end has arrived yet. This also
 * stops a client from holding a connection - and a slot against the
 * connection limit - open indefinitely by dribbling header bytes that never
 * reach the terminating blank line.
 */
// ----------------------------------------------------------------------

bool AsyncConnection::headerSectionTooLarge() const
{
  // A header section which has already been read was tested when it was received
  if (itsMaxHeaderSize == 0 || itsBuffer.size() <= itsMaxHeaderSize ||
      itsRequestReader.headComplete())
    return false;

  const std::string_view head(itsBuffer.data(), itsMaxHeaderSize);
  return head.find("\r\n\r\n") == std::string_view::npos;
}

// ----------------------------------------------------------------------
/*!
 * \brief Handle a request which has not been completely received yet
 */
// ----------------------------------------------------------------------

void AsyncConnection::handleIncompleteRequest()
{
  // Request is not successfully parsed, attempt to get more data from socket and try
  // again - unless the client is waiting for us to accept its body first.
  if (handleExpectContinue())
    startRead();
}

// ----------------------------------------------------------------------
/*!
 * \brief Handle a socket read error
 */
// ----------------------------------------------------------------------

void AsyncConnection::handleReadError(const boost::system::error_code& e)
{
  // No request can arrive on this connection any more. Cancel the timer, whose pending
  // handler holds a reference to the connection, and close the socket now. Otherwise a socket
  // the client has closed stays in CLOSE_WAIT until the (keep-alive) timeout expires, and
  // such sockets count against the connection limit: with clients which close the
  // connection after each request, a busy server ends up refusing connections with 503.
  {
    SmartMet::Spine::WriteLock lock(itsMutex);
    ++itsTimerGeneration;
    itsTimeoutTimer->cancel();
  }
  closeSocket();

  if (e == boost::asio::error::eof)
  {
    // Peer closed the socket or timeout has occurred
    // Abort this connection
    return;
  }

  if (itsIdle)
  {
    // An idle persistent connection went away: either the client closed it, or the
    // keep-alive timeout reaped it here. Both are the expected end of a reused
    // connection and are not worth a log entry.
    return;
  }

  if (e == boost::asio::error::operation_aborted)
  {
    // This connection has been timed out
    reportInfo("Connection timeout");
  }
  else
  {
    // Some other error occurred in reading, handle it somehow
    std::stringstream ss;
    ss << e.message();
    reportInfo("Error occurred while reading socket: " + ss.str());
  }
}

bool AsyncConnection::handleExpectContinue()
{
  try
  {
    if (itsExpectHandled || !itsRequestReader.headComplete())
      return true;  // Decided already, or the header section is still on its way

    const auto head = peekRequestHead(itsBuffer);
    if (!head.complete)
      return true;  // Header section is still on its way

    itsExpectHandled = true;  // One decision per request, whatever it is

    if (head.expect.empty())
      return true;

    // "Expect" is an HTTP/1.1 mechanism. An interim response must never be sent
    // to an HTTP/1.0 client (RFC 9112 9.4): it has no notion of one and would
    // read the 100 as the final answer to its request.
    if (negotiateVersion(head.version) != "1.1")
      return true;

    if (hasHeaderToken(head.expect, "100-continue"))
    {
      // Tell the client to go ahead and send the body it is holding back.
      // Without this it waits for its own timeout and the request never
      // completes - which is why this cannot wait for a parseable request.
      static const std::string continueReply = "HTTP/1.1 100 Continue\r\n\r\n";

      boost::system::error_code err;
      if (itsEncryptionEnabled)
        boost::asio::write(itsSocket, boost::asio::buffer(continueReply), err);
      else
        boost::asio::write(socket(), boost::asio::buffer(continueReply), err);

      if (err)
      {
        itsFinalStatus = err;
        itsKeepAlive = false;
        return false;
      }

      return true;
    }

    // An expectation we do not understand cannot be met (RFC 9110 10.1.1).
    reportInfo("Unsupported expectation '" + head.expect + "', rejecting the request");
    itsKeepAlive = false;
    rejectRequest(SmartMet::Spine::HTTP::Status::expectation_failed);
    return false;
  }
  catch (...)
  {
    Fmi::Exception ex(
        BCP, "Operation failed! AsyncConnection::handleExpectContinue aborted", nullptr);
    std::cerr << ex.getStackTrace();
    return false;
  }
}

void AsyncConnection::stripHopByHopHeaders()
{
  try
  {
    // Connection-management headers. They apply to the single hop the request
    // arrived over and must not reach a handler, nor be forwarded by the
    // frontend to a backend (RFC 9110 7.6.1).
    //
    // Transfer-Encoding is not in this list because parseOneRequest has already
    // removed it: a chunked body is decoded during parsing and the header is
    // replaced by the Content-Length of the decoded body, so what reaches a
    // handler - or a backend, via the frontend - is an ordinary message.
    static const std::array<const char*, 7> hopByHop = {"Connection",
                                                        "Keep-Alive",
                                                        "Proxy-Connection",
                                                        "Proxy-Authenticate",
                                                        "Proxy-Authorization",
                                                        "TE",
                                                        "Trailer"};

    // Whatever the Connection header itself names is hop-by-hop too, so collect
    // those before the header is removed.
    std::vector<std::string> listed;
    const auto connection = itsRequest->getHeader("Connection");
    if (connection)
    {
      std::size_t pos = 0;
      while (pos <= connection->size())
      {
        std::size_t end = connection->find(',', pos);
        if (end == std::string::npos)
          end = connection->size();

        const std::size_t first = connection->find_first_not_of(" \t", pos);
        if (first != std::string::npos && first < end)
        {
          const std::size_t last = connection->find_last_not_of(" \t", end - 1);
          listed.push_back(connection->substr(first, last - first + 1));
        }
        pos = end + 1;
      }
    }

    for (const auto* name : hopByHop)
      itsRequest->removeHeader(name);

    for (const auto& name : listed)
      itsRequest->removeHeader(name);
  }
  catch (...)
  {
    Fmi::Exception ex(
        BCP, "Operation failed! AsyncConnection::stripHopByHopHeaders aborted", nullptr);
    std::cerr << ex.getStackTrace();
  }
}

void AsyncConnection::rejectConnection()
{
  try
  {
    // The connection was never started, so there is no timer to cancel and no
    // request to report. Answer with a framed 503 so a legitimate client backs
    // off instead of seeing an unexplained reset, then close.
    itsKeepAlive = false;
    itsResponseVersion = "1.0";  // Nothing has been read, so the version is unknown
    sendStockReply(SmartMet::Spine::HTTP::Status::service_unavailable);
  }
  catch (...)
  {
    Fmi::Exception ex(BCP, "Operation failed! AsyncConnection::rejectConnection aborted", nullptr);
    std::cerr << ex.getStackTrace();
  }
}

bool AsyncConnection::evaluateKeepAlive() const
{
  try
  {
    if (!itsKeepAliveEnabled)
      return false;

    // Do not invite a client to reuse a socket the server is about to close anyway
    if (itsServer->isShutdownRequested())
      return false;

    // Recycle the connection after a while so that clients are periodically
    // redistributed over the backends and no socket is held forever.
    if (itsMaxKeepAliveRequests > 0 && itsRequestCount >= itsMaxKeepAliveRequests)
      return false;

    const auto connection = itsRequest->getHeader("Connection");

    if (itsResponseVersion == "1.1")
    {
      // HTTP/1.1: persistent by default, the client opts out with "Connection: close"
      return !(connection && hasHeaderToken(*connection, "close"));
    }

    // HTTP/1.0: no persistent connections in the standard, so the client has to opt in
    // with the keep-alive extension. Some HTTP/1.0 era clients and proxies send that
    // request in "Proxy-Connection" instead; the header never had any meaning beyond
    // this HTTP/1.0 hack and is deliberately not consulted for HTTP/1.1 requests.
    if (connection)
      return hasHeaderToken(*connection, "keep-alive");

    const auto proxyConnection = itsRequest->getHeader("Proxy-Connection");
    return proxyConnection && hasHeaderToken(*proxyConnection, "keep-alive");
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// Single exit point for a response that was delivered completely and successfully.
// May be called from an io_service thread or from a thread pool thread.
void AsyncConnection::finishResponse()
{
  try
  {
    if (!itsKeepAlive || hasTimedOut || itsServer->isShutdownRequested())
    {
      // Not reusing the socket. The caller drops the last reference to this connection
      // right after returning, and the destructor shuts the socket down.
      return;
    }

    // Reset the per-request state. The client IP is carried over: it identifies the
    // connection in the error reports and in the connection-finished hooks also while
    // no request is being handled.
    const std::string clientIP = itsRequest->getClientIP();

    // itsBuffer is deliberately not cleared: handleRead() erased exactly the
    // bytes this message occupied, so whatever remains is the next request,
    // already delivered by a pipelining client.
    itsSentBytes = 0;
    itsTotalStreamedBytes = 0;
    itsDeclaredContentLength = 0;
    itsResponseString.clear();
    itsRequest = std::make_unique<SmartMet::Spine::HTTP::Request>();
    itsRequest->setClientIP(clientIP);
    itsResponse = std::make_unique<SmartMet::Spine::HTTP::Response>();
    itsResponseVersion = "1.0";
    itsQueryIsFast = false;
    itsAdminQuery = false;
    itsKeepAlive = false;
    itsExpectHandled = false;
    itsHeadRequest = false;
    itsBackendNotified = false;

    // A pipelined next request is already here, so the connection is not idle
    // and the timer bounds reading that request rather than waiting for one.
    // Must be decided before arming the timer, which is what tells handleTimer
    // whether an expiry means "drop a stale idle connection" or "408".
    const bool pipelined = !itsBuffer.empty();
    itsIdle = !pipelined;

    // The timer was cancelled when the request was handed to a plugin, so that a slow
    // plugin is not killed by the request timeout. Rearm it for whichever wait comes
    // next.
    armTimer(pipelined ? itsTimeout : itsKeepAliveTimeout);

    if (pipelined)
    {
      // Answer the buffered request without going to the socket. Posted rather
      // than called directly so that a client which pipelines many requests
      // does not nest one whole request/response cycle inside the previous
      // one's stack frame. Responses stay in request order because a connection
      // only ever has one request in flight.
      boost::asio::post(itsIoService,
                        [me = shared_from_this()]()
                        { me->handleRead(boost::system::error_code(), 0); });
      return;
    }

    startRead();
  }
  catch (...)
  {
    Fmi::Exception ex(BCP, "Operation failed! AsyncConnection::finishResponse aborted", nullptr);
    std::cerr << ex.getStackTrace();
  }
}

// Calls SmartMet plugins. This function is always called from within the thread pool
void AsyncConnection::handleCompletedRead(SmartMet::Spine::HandlerView& theHandlerView)
{
  try
  {
    // Read was successful, cancel timeout. The generation bump invalidates a
    // firing that was already dequeued on another io thread, which cancel()
    // alone cannot stop.
    {
      SmartMet::Spine::WriteLock lock(itsMutex);

      // The request waited in the pool until the timeout: the client has already been sent
      // a 408 and the connection has been closed.
      if (hasTimedOut)
        return;

      ++itsTimerGeneration;
      itsTimeoutTimer->cancel();
    }

    // A worker may have waited in the pool longer than the client waited
    // for the response. Probe before hooks and plugin dispatch, without
    // consuming pipelined input. As in createCancellationToken, a FIN can
    // also mean a legitimate half-close, so respect the handler's policy.
    if (theHandlerView.getCancelOnDisconnect() && clientHasDisconnected(socket().native_handle()))
    {
      closeSocket();
      return;
    }

    // Call connection started - hooks
    itsReactor.callClientConnectionStartedHooks(itsRequest->getClientIP());

    if (itsDumpRequests)
    {
      auto requestString = dumpRequest(*itsRequest);
      reportInfo(requestString);
    }

    // Handle the request. Code which checks Fmi::check_cancelled() stops if the time limit
    // of the plugin is exceeded or if the client closes the connection, and the response
    // is then replaced in HandlerView.
    // The token stays current while a streamed response is produced, see getStreamChunk().
    itsHandlingStarted = std::chrono::steady_clock::now();
    itsCancellation = createCancellationToken(theHandlerView);
    itsCancellationPlugin = theHandlerView.getPluginName();
    bool success = false;
    {
      Fmi::CancellationScope scope(itsCancellation);
      success = theHandlerView.handle(itsReactor, *itsRequest, *itsResponse);
    }

    if (itsCancellation->interrupted())
    {
      reportCancellation("");

      // Nobody is waiting for the response
      if (itsCancellation->reason() == Fmi::CancellationToken::Reason::Disconnected)
        return;
    }

    if (!success)
    {
      // Incoming IP not if filter whitelist

      sendStockReply(SmartMet::Spine::HTTP::Status::bad_request);

      return;
    }

    if (itsHeadRequest)
    {
      // No body is produced at all: a streamed or chunked response is collapsed
      // here rather than started, so the plugin's streamer is never pulled.
      this->setServerHeaders();
      this->startRegularReply();
      return;
    }

    if (itsResponse->hasStreamContent())
    {
      if (itsResponse->isGatewayResponse)
      {
        this->startGatewayReply();
      }

      else if (itsResponse->getChunked())
      {
        this->setServerHeaders();
        this->startChunkedReply();
      }
      else
      {
        this->setServerHeaders();
        this->startStreamReply();
      }
    }
    else
    {
      this->setServerHeaders();
      this->startRegularReply();
    }
  }
  catch (...)
  {
    // Dump stack trace to find possible causes
    Fmi::Exception ex(
        BCP, "Operation failed! AsyncConnection::handleCompletedRead aborted", nullptr);
    std::cerr << ex.getStackTrace();
    // Must not continue throwing here or the server will terminate
    // std::cerr << "Operation failed! AsyncConnection::handleCompletedRead aborted\n";
  }
}

// The token for cancelling the request: the time limit of the plugin, and if enabled, a
// probe noticing a client which has closed the connection
std::shared_ptr<Fmi::CancellationToken> AsyncConnection::createCancellationToken(
    const SmartMet::Spine::HandlerView& theHandlerView)
{
  auto token = std::make_shared<Fmi::CancellationToken>();

  // Admin requests are not limited, they may for example wait for a reload. Nor is the
  // frontend's proxying, the frontend has a backend timeout of its own. The limit of the
  // plugin's handler comes from plugins.<name>.request_timeout, the plugin itself or the
  // settimeout admin request.
  if (!itsAdminQuery && !theHandlerView.isCatchNoMatch())
  {
    const auto timeout = theHandlerView.getRequestTimeout();
    if (timeout > 0)
      token->setDeadline(Fmi::CancellationToken::Clock::now() + std::chrono::seconds(timeout));
  }

  // A client which has only closed its sending side after the request (a half-close) looks
  // the same as one which has left, so the probe is used only where clients do not do that,
  // such as behind a frontend
  if (!theHandlerView.getCancelOnDisconnect())
    return token;

  // Probe only while the connection exists, a closed descriptor may already have been
  // reused for another connection
  auto handling = std::weak_ptr<AsyncConnection>(shared_from_this());
  const int fd = socket().native_handle();
  token->setProbe(
      [handling, fd]()
      {
        const auto connection = handling.lock();
        if (connection && clientHasDisconnected(fd))
          return Fmi::CancellationToken::Reason::Disconnected;
        return Fmi::CancellationToken::Reason::None;
      },
      std::chrono::seconds(1));

  return token;
}

void AsyncConnection::reportCancellation(const std::string& theWhen)
{
  const std::chrono::duration<double> elapsed =
      std::chrono::steady_clock::now() - itsHandlingStarted;
  reportInfo(std::string(Fmi::to_string(itsCancellation->reason())) + ", the " +
             itsCancellationPlugin + " request was cancelled" + theWhen + " after " +
             Fmi::to_string("%.1f", elapsed.count()) + " seconds");
}

// This function is always called from within the thread pool
bool AsyncConnection::getStreamChunk(std::string& theChunk)
{
  if (!itsCancellation)
  {
    theChunk = itsResponse->getContent();
    return true;
  }

  // Interrupts the streamer at a boost interruption point once the request is cancelled
  Fmi::CancellationScope scope(itsCancellation);
  auto watch = itsReactor.getRequestWatcher().watch(itsCancellation);

  std::exception_ptr error;
  try
  {
    theChunk = itsResponse->getContent();
  }
  catch (...)
  {
    error = std::current_exception();
  }

  // Clears an interruption the streamer did not notice
  const bool interrupted = watch.stop();

  // The streamer may also have caught the cancellation itself, the response is incomplete
  // in either case
  if (!itsCancellation->interrupted() && !(error && interrupted))
  {
    if (error)
      std::rethrow_exception(error);
    return true;
  }

  reportCancellation(" while streaming the response, " + Fmi::to_string(itsTotalStreamedBytes) +
                     " bytes sent,");

  // The response cannot be completed, closing the connection shows the client that it
  // is incomplete
  itsKeepAlive = false;
  closeSocket();
  return false;
}

// Handle gateway writes. This function is always called from within the thread pool
void AsyncConnection::startGatewayReply()
{
  try
  {
    // This response is a gateway response, simply stream its content to client without any
    // modifications.
    //
    // The frontend forwards the backend's status line, headers and body verbatim, so this
    // server neither knows how the body is framed nor is able to inject a Connection
    // header of its own. The connection therefore cannot be reused. This is consistent
    // with what the client actually sees: the frontend asks its backends for
    // "Connection: close", so the forwarded headers announce the close as well.
    itsKeepAlive = false;

    // Get first chunk

    this->getNextChunk();
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// start chunked write. This function is always called from within the thread pool
void AsyncConnection::preparePendingHeaders()
{
  try
  {
    itsPendingHeaders = itsResponse->headersToString();
  }
  catch (const std::exception&)
  {
    reportInfo("Response status not set, defaulting to 501 Not Implemented");
    itsResponse->setStatus(SmartMet::Spine::HTTP::Status::not_implemented, true);
    itsPendingHeaders = itsResponse->headersToString();
  }
}

bool AsyncConnection::flushPendingHeaders()
{
  if (itsPendingHeaders.empty())
    return true;

  boost::system::error_code e;
  if (itsEncryptionEnabled)
    boost::asio::write(itsSocket, boost::asio::buffer(itsPendingHeaders), e);
  else
    boost::asio::write(socket(), boost::asio::buffer(itsPendingHeaders), e);

  itsPendingHeaders.clear();

  if (e)
  {
    reportInfo("Unable to send stream response headers to " + itsRequest->getClientIP() +
               ". Reason: " + e.message());
    itsFinalStatus = e;
    return false;
  }

  return true;
}

void AsyncConnection::startChunkedReply()
{
  try
  {
    // Content is to be sent using chunked content encoding. A message must never
    // carry both framings (RFC 9112 6.1): a recipient that honoured the
    // Content-Length instead would stop mid-stream and read the remaining chunks
    // as the next response, so drop anything a plugin may have set.
    itsResponse->setHeader("Transfer-Encoding", "chunked");
    itsResponse->removeHeader("Content-Length");

    // The header section is not written here: getNextChunkedChunk() sends it with
    // the first chunk when there is one ready, which is one packet rather than two.
    preparePendingHeaders();

    // Get first chunk
    this->getNextChunkedChunk();
  }
  catch (...)
  {
    Fmi::Exception ex(BCP, "Operation failed! AsyncConnection::startChunkedReply aborted", nullptr);
    std::cerr << ex.getStackTrace();
    // std::cerr << "Operation failed! AsyncConnection::startChunkedReply aborted\n";
  }
}

// Response is streamed without chunked encoding. This function is always called from within the
// thread pool
void AsyncConnection::startStreamReply()
{
  try
  {
    // Set Content-Length header, just to be sure
    itsDeclaredContentLength = itsResponse->getContentLength();
    itsResponse->setHeader(
        "Content-Length",
        std::to_string(static_cast<long long unsigned int>(itsDeclaredContentLength)));

    // The header section is not written here: getNextChunk() sends it with the
    // first chunk when there is one ready, which is one packet rather than two.
    preparePendingHeaders();

    // Get first chunk

    this->getNextChunk();
  }
  catch (...)
  {
    Fmi::Exception ex(BCP, "Operation failed! AsyncConnection::startStreamReply aborted", nullptr);
    std::cerr << ex.getStackTrace();
    // std::cerr << "Operation failed! AsyncConnection::startStreamReply aborted\n";
  }
}

// perform a single chunked write
void AsyncConnection::writeChunkedReply(const boost::system::error_code& e,
                                        std::size_t bytes_transferred)
{
  try
  {
    itsFinalStatus = e;

    if (!e)
    {
      itsSentBytes += bytes_transferred;

      if (itsSentBytes < itsResponseString.size())
      {
        // Still something left to send

        // Start async write to socket
        auto remaining_buffer = boost::asio::buffer(itsResponseString) + itsSentBytes;
        if (itsEncryptionEnabled)
        {
          itsSocket.async_write_some(boost::asio::buffer(remaining_buffer),
                                     [me = shared_from_this()](const boost::system::error_code& err,
                                                               std::size_t bytes_transferred)
                                     { me->writeChunkedReply(err, bytes_transferred); });
        }
        else
        {
          socket().async_write_some(boost::asio::buffer(remaining_buffer),
                                    [me = shared_from_this()](const boost::system::error_code& err,
                                                              std::size_t bytes_transferred)
                                    { me->writeChunkedReply(err, bytes_transferred); });
        }
      }
      else
      {
        scheduleChunkedChunkGetter();
      }
    }
    else
    {
      // The body was cut short, so the client cannot tell where the next response would
      // begin even if the socket still worked. Never reuse the connection.
      itsKeepAlive = false;
      sendStockReply(SmartMet::Spine::HTTP::Status::service_unavailable);
      reportInfo("Error in chunked reply send to " + itsRequest->getClientIP() +
                 ". Reason: " + e.message() + ". Code: " + Fmi::to_string(e.value()));
      // Log the aborted stream with the bytes delivered so far.
      finalizeStreamLogging();
      notifyBackendFinished(itsResponse->getStreamingStatus());
    }
  }
  catch (...)
  {
    Fmi::Exception ex(BCP, "Operation failed! AsyncConnection::writeChunkedReply", nullptr);
    std::cerr << ex.getStackTrace();
    // std::cerr << "Operation failed! AsyncConnection::writeChunkedReply aborted\n";
  }
}

// finalize chunked response write
void AsyncConnection::finalizeChunkedReply(const boost::system::error_code& e,
                                           std::size_t bytes_transferred)
{
  try
  {
    itsFinalStatus = e;

    if (!e)
    {
      itsSentBytes += bytes_transferred;

      if (itsSentBytes < itsResponseString.size())
      {
        // Still something left to send

        // Start async write to socket
        auto remaining_buffer = boost::asio::buffer(itsResponseString) + itsSentBytes;
        if (itsEncryptionEnabled)
        {
          itsSocket.async_write_some(boost::asio::buffer(remaining_buffer),
                                     [me = shared_from_this()](const boost::system::error_code& err,
                                                               std::size_t bytes_transferred)
                                     { me->finalizeChunkedReply(err, bytes_transferred); });
        }
        else
        {
          socket().async_write_some(boost::asio::buffer(remaining_buffer),
                                    [me = shared_from_this()](const boost::system::error_code& err,
                                                              std::size_t bytes_transferred)
                                    { me->finalizeChunkedReply(err, bytes_transferred); });
        }
      }
      else
      {
        // Final chunk has been sent — the streamed response is complete.
        finalizeStreamLogging();
        finishResponse();
      }
    }
    else
    {
      itsKeepAlive = false;
      sendStockReply(SmartMet::Spine::HTTP::Status::service_unavailable);
      reportInfo("Error in finalizing chunked reply send to " + itsRequest->getClientIP() +
                 ". Reason: " + e.message() + ". Code: " + Fmi::to_string(e.value()));
      // Log the aborted stream with the bytes delivered so far.
      finalizeStreamLogging();
    }
  }
  catch (...)
  {
    Fmi::Exception ex(
        BCP, "Operation failed! AsyncConnection::finalizeChunkedReply aborted", nullptr);
    std::cerr << ex.getStackTrace();
    // std::cerr << "Operation failed! AsyncConnection::finalizeChunkedReply aborted\n";
  }
}

// This function is always called from within the thread pool
void AsyncConnection::getNextChunk()
{
  try
  {
    auto streamStatus = itsResponse->getStreamingStatus();

    if (streamStatus == SmartMet::Spine::HTTP::ContentStreamer::StreamerStatus::OK)
    {
      std::string contentstring;
      if (!getStreamChunk(contentstring))
        return;

      if (!contentstring.empty())
      {
        // Account this chunk's body bytes for the deferred access log. The header
        // section rides along on the wire but is not body, so it is not counted.
        itsTotalStreamedBytes += contentstring.size();

        // Send received data, with the header section in front of it when this is
        // the first chunk: one write, and so one packet, instead of two.
        itsResponseString = itsPendingHeaders + contentstring;
        itsPendingHeaders.clear();

        // Reset sent bytes counter, this is a new chunk
        itsSentBytes = 0;

        // Schedule next async write operation
        if (itsEncryptionEnabled)
        {
          itsSocket.async_write_some(boost::asio::buffer(itsResponseString),
                                     [me = shared_from_this()](const boost::system::error_code& err,
                                                               std::size_t bytes_transferred)
                                     { me->writeStreamReply(err, bytes_transferred); });
        }
        else
        {
          socket().async_write_some(boost::asio::buffer(itsResponseString),
                                    [me = shared_from_this()](const boost::system::error_code& err,
                                                              std::size_t bytes_transferred)
                                    { me->writeStreamReply(err, bytes_transferred); });
        }
      }
      else
      {
        // Nothing to send yet. The head is not held back waiting for a stream that
        // may take seconds to produce its first bytes, so it goes on its own.
        if (!flushPendingHeaders())
          return;

        // Empty chunk but stream is ok, reschedule for later
        scheduleChunkGetter();
      }
    }
    else
    {
      // A stream that ended without ever producing a chunk still owes the client
      // its header section.
      if (!flushPendingHeaders())
        return;

      // Stream status is EXIT, finalize the send. The streamed response is
      // complete: write the deferred access-log entry with the real size.
      finalizeStreamLogging();

      // Tell the backend heartbeat hooks how the backend conversation ended.
      // Keyed on the backend having been recorded rather than on the response
      // being a raw gateway passthrough: the frontend now re-emits a backend
      // response as an ordinary framed response, and the heartbeat must still
      // see it.
      notifyBackendFinished(streamStatus);

      if (itsKeepAlive && itsTotalStreamedBytes != itsDeclaredContentLength)
      {
        // Reusing the connection requires the body to be framed exactly as announced.
        // The streamer stopped after a different number of bytes than the Content-Length
        // header promised, so the client cannot find the start of the next response and
        // the socket has to be closed instead.
        reportInfo("Streamed response delivered " + Fmi::to_string(itsTotalStreamedBytes) +
                   " bytes instead of the announced " + Fmi::to_string(itsDeclaredContentLength) +
                   ", closing the connection");
        itsKeepAlive = false;
      }

      finishResponse();
    }
  }
  catch (...)
  {
    Fmi::Exception ex(BCP, "Operation failed! AsyncConnection::getNextChunk aborted", nullptr);
    std::cerr << ex.getStackTrace();
    // std::cerr << "Operation failed! AsyncConnection::getNextChunk aborted\n";
  }
}

//	This function is always called from within the thread pool
void AsyncConnection::getNextChunkedChunk()
{
  try
  {
    auto streamStatus = itsResponse->getStreamingStatus();

    if (streamStatus == SmartMet::Spine::HTTP::ContentStreamer::StreamerStatus::OK)
    {
      std::string contentstring;
      if (!getStreamChunk(contentstring))
        return;

      if (!contentstring.empty())
      {
        std::size_t length = contentstring.size();

        // Account this chunk's body bytes for the deferred access log.
        // The hex length + CRLF framing is transport overhead and is
        // deliberately excluded so the logged size matches the response
        // body size, like non-chunked responses.
        itsTotalStreamedBytes += length;

        std::string hexlength = convertToHex(length);

        // This is new chunk, zero the counter and set response string. The header
        // section goes in front of it when this is the first chunk: one write, and
        // so one packet, instead of two.
        itsResponseString = itsPendingHeaders + hexlength + "\r\n" + contentstring + "\r\n";
        itsPendingHeaders.clear();

        itsSentBytes = 0;

        // Schedule the next asynchronous write
        if (itsEncryptionEnabled)
        {
          itsSocket.async_write_some(boost::asio::buffer(itsResponseString),
                                     [me = shared_from_this()](const boost::system::error_code& err,
                                                               std::size_t bytes_transferred)
                                     { me->writeChunkedReply(err, bytes_transferred); });
        }
        else
        {
          socket().async_write_some(boost::asio::buffer(itsResponseString),
                                    [me = shared_from_this()](const boost::system::error_code& err,
                                                              std::size_t bytes_transferred)
                                    { me->writeChunkedReply(err, bytes_transferred); });
        }
      }
      else
      {
        // Nothing to send yet, so the head goes on its own rather than waiting for
        // a stream that may take seconds to produce its first bytes.
        if (!flushPendingHeaders())
          return;

        // Empty chunk received but stream is ok, reschedule for later
        scheduleChunkedChunkGetter();
      }
    }
    else
    {
      // The stream has ended, one way or the other. Tell the backend heartbeat
      // hooks how the backend conversation went - the Content-Length stream path
      // does the same in getNextChunk(), and without this a backend that keeps
      // dying mid-chunked-body would never be flagged through the hooks.
      notifyBackendFinished(streamStatus);

      if (streamStatus != SmartMet::Spine::HTTP::ContentStreamer::StreamerStatus::EXIT_OK)
      {
        // The streamer failed mid-body. Sending the terminal chunk now would
        // frame the truncated content as a complete chunked message, and
        // neither the client nor any cache between here and it could tell it
        // apart from success. Leave the body unterminated and close the
        // connection, so the truncation stays visible - the equivalent of the
        // announced-length check on the Content-Length stream path.
        //
        // The header section is sent first if it is still pending, which it is
        // when the stream failed before producing a single chunk. That leaves the
        // client looking at a chunked response that stops without terminating -
        // exactly what it saw back when the head was written up front, rather
        // than a connection that closed having said nothing at all.
        (void)flushPendingHeaders();

        finalizeStreamLogging();
        reportInfo("Chunked response stream failed mid-body, closing the connection unterminated");
        itsKeepAlive = false;
        closeSocket();
        return;
      }

      // Finalize the chunked send. A stream that ended without ever producing a
      // chunk still owes its header section, so it goes out with the terminator.
      itsResponseString = itsPendingHeaders + "0\r\n\r\n";
      itsPendingHeaders.clear();

      itsSentBytes = 0;

      if (itsEncryptionEnabled)
      {
        itsSocket.async_write_some(boost::asio::buffer(itsResponseString),
                                   [me = shared_from_this()](const boost::system::error_code& err,
                                                             std::size_t bytes_transferred)
                                   { me->finalizeChunkedReply(err, bytes_transferred); });
      }
      else
      {
        socket().async_write_some(boost::asio::buffer(itsResponseString),
                                  [me = shared_from_this()](const boost::system::error_code& err,
                                                            std::size_t bytes_transferred)
                                  { me->finalizeChunkedReply(err, bytes_transferred); });
      }
    }
  }
  catch (...)
  {
    Fmi::Exception ex(
        BCP, "Operation failed! AsyncConnection::getNextChunkedChunk aborted", nullptr);
    std::cerr << ex.getStackTrace();
    // std::cerr << "Operation failed! AsyncConnection::getNextChunkedChunk aborted\n";
  }
}

// Does a single write from the current stream buffer
void AsyncConnection::writeStreamReply(const boost::system::error_code& e,
                                       std::size_t bytes_transferred)
{
  try
  {
    itsFinalStatus = e;

    if (!e)
    {
      itsSentBytes += bytes_transferred;

      if (itsSentBytes < itsResponseString.size())
      {
        // Still something left to send

        // Start async write to socket
        auto remaining_buffer = boost::asio::buffer(itsResponseString) + itsSentBytes;
        if (itsEncryptionEnabled)
        {
          itsSocket.async_write_some(boost::asio::buffer(remaining_buffer),
                                     [me = shared_from_this()](const boost::system::error_code& err,
                                                               std::size_t bytes_transferred)
                                     { me->writeStreamReply(err, bytes_transferred); });
        }
        else
        {
          socket().async_write_some(boost::asio::buffer(remaining_buffer),
                                    [me = shared_from_this()](const boost::system::error_code& err,
                                                              std::size_t bytes_transferred)
                                    { me->writeStreamReply(err, bytes_transferred); });
        }
      }
      else
      {
        scheduleChunkGetter();
      }
    }
    else
    {
      itsKeepAlive = false;
      sendStockReply(SmartMet::Spine::HTTP::Status::service_unavailable);
      reportInfo("Error in stream reply send to " + itsRequest->getClientIP() +
                 ". Reason: " + e.message());
      // Log the aborted stream with the bytes delivered so far.
      finalizeStreamLogging();
      notifyBackendFinished(itsResponse->getStreamingStatus());
    }
  }
  catch (...)
  {
    Fmi::Exception ex(BCP, "Operation failed! AsyncConnection::writeStreamReply aborted", nullptr);
    std::cerr << ex.getStackTrace();
    // std::cerr << "Operation failed! AsyncConnection::writeStreamReply aborted\n";
  }
}

void AsyncConnection::writeRegularReply(const boost::system::error_code& e,
                                        std::size_t bytes_transferred)
{
  try
  {
    itsFinalStatus = e;

    if (!e)
    {
      itsSentBytes += bytes_transferred;

      if (itsSentBytes < itsResponseString.size())
      {
        // Still something left to send

        // Start async write to socket
        auto remaining_buffer = boost::asio::buffer(itsResponseString) + itsSentBytes;
        if (itsEncryptionEnabled)
        {
          itsSocket.async_write_some(boost::asio::buffer(remaining_buffer),
                                     [me = shared_from_this()](const boost::system::error_code& err,
                                                               std::size_t bytes_transferred)
                                     { me->writeRegularReply(err, bytes_transferred); });
        }
        else
        {
          socket().async_write_some(boost::asio::buffer(remaining_buffer),
                                    [me = shared_from_this()](const boost::system::error_code& err,
                                                              std::size_t bytes_transferred)
                                    { me->writeRegularReply(err, bytes_transferred); });
        }
        return;
      }

      // If we are here, everything has been sent. Either wait for the next request on
      // this connection or let it close.
      notifyBackendFinished(SmartMet::Spine::HTTP::ContentStreamer::StreamerStatus::EXIT_OK);
      finishResponse();
    }
    else
    {
      itsKeepAlive = false;
      sendStockReply(SmartMet::Spine::HTTP::Status::service_unavailable);
      reportInfo("Error in reply send to " + itsRequest->getClientIP() +
                 ". Reason: " + e.message());
    }
  }
  catch (...)
  {
    Fmi::Exception ex(BCP, "Operation failed! AsyncConnection::writeRegularReply aborted", nullptr);
    std::cerr << ex.getStackTrace();
    // std::cerr << "Operation failed! AsyncConnection::writeRegularReply aborted\n";
  }
}

// Fire the response's deferred access-log finalizer with the total body
// bytes streamed. Runs at most once (the handler removes itself), so this
// is safe to call from every stream terminal path: normal completion, send
// errors, and client disconnects. No-op for responses that did not register
// a finalizer (non-streamed, or logging disabled for the handler).
// Report the outcome of a backend conversation to the hooks that track backend
// health (sputnik's heartbeat). Runs at most once per response, and only for
// responses that actually came from a backend.
void AsyncConnection::notifyBackendFinished(
    SmartMet::Spine::HTTP::ContentStreamer::StreamerStatus theStatus)
{
  try
  {
    if (itsBackendNotified || !itsResponse || itsResponse->itsOriginatingBackend.empty())
      return;

    itsBackendNotified = true;
    itsReactor.callBackendConnectionFinishedHooks(
        itsResponse->itsOriginatingBackend, itsResponse->itsBackendPort, theStatus);
  }
  catch (...)
  {
    Fmi::Exception ex(BCP, "Operation failed! AsyncConnection::notifyBackendFinished", nullptr);
    std::cerr << ex.getStackTrace();
  }
}

void AsyncConnection::finalizeStreamLogging()
{
  try
  {
    if (itsResponse)
      itsResponse->runStreamCompletionHandler(itsTotalStreamedBytes);
  }
  catch (...)
  {
    Fmi::Exception ex(BCP, "Operation failed! AsyncConnection::finalizeStreamLogging", nullptr);
    std::cerr << ex.getStackTrace();
  }
}

// Prepare unstreamed writes
void AsyncConnection::startRegularReply()
{
  try
  {
    // A streamed response only reaches this function for a HEAD request, where
    // there is no buffered body to compress and asking the streamer for one
    // would run the plugin's producer for a body nobody will read.
    const bool streamed = itsResponse->hasStreamContent();

    // Regular response
    // Compress response if its greater than limit and client accepts
    if (itsCanGzipResponse && !streamed)
    {
      auto encoding = select_content_encoding(
          *itsRequest, *itsResponse, itsCompressLimit, itsReactor.getOptions().contentCodings);
      if (!encoding.empty())
        compress_response(*itsResponse, encoding);
    }

    // A 304 tells a cache which of its stored variants to use, and the variants
    // differ in their content coding. Plugins know only the entity-tag of the
    // data, and a 304 has no body to encode, so name the variant the client
    // said it holds. Echoing the tag of the data instead makes a cache holding
    // several variants serve one the request did not ask for.
    if (itsResponse->getStatus() == SmartMet::Spine::HTTP::Status::not_modified)
    {
      auto etag = itsResponse->getHeader("ETag");
      if (etag)
        itsResponse->setHeader("ETag", SmartMet::Spine::HTTP::notModifiedETag(*itsRequest, *etag));
    }

    if (statusHasNoBody(itsResponse->getStatus()))
    {
      // 1xx, 204 and 304 are framed by the status code itself: the message ends
      // at the header section, whatever the headers claim (RFC 9110 15.3.5,
      // 15.4.5). Sending a body - or a Content-Length promising one - would
      // desynchronise the next response on a persistent connection, since the
      // client stops reading at the end of the headers.
      itsResponse->setContent(std::string());
      itsResponse->removeHeader("Content-Length");
      itsResponse->removeHeader("Transfer-Encoding");
    }
    else if (itsHeadRequest && itsResponse->getChunked())
    {
      // The GET would have been sent chunked, which announces no length, so
      // neither does the answer to HEAD.
      itsResponse->removeHeader("Content-Length");
      itsResponse->removeHeader("Transfer-Encoding");
    }
    else
    {
      // Set Content-Length header, as it may change during compression
      itsResponse->setHeader(
          "Content-Length",
          std::to_string(static_cast<long long unsigned int>(itsResponse->getContentLength())));
    }

    std::string headers;
    std::string content;

    try
    {
      headers = itsResponse->headersToString();
    }
    catch (const std::exception&)
    {
      reportInfo("Response status not set, defaulting to 501 Not Implemented");
      itsResponse->setStatus(SmartMet::Spine::HTTP::Status::not_implemented, true);

      headers = itsResponse->headersToString();
    }

    // RFC 9110 9.3.2: a HEAD response carries the header fields describing the
    // content GET would have returned, but not the content itself.
    if (itsHeadRequest)
      itsResponseString = headers;
    else
    {
      content = itsResponse->getContent();
      itsResponseString = headers + content;
    }

    // Start async write to socket
    if (itsEncryptionEnabled)
    {
      itsSocket.async_write_some(boost::asio::buffer(itsResponseString),
                                 [me = shared_from_this()](const boost::system::error_code& err,
                                                           std::size_t bytes_transferred)
                                 { me->writeRegularReply(err, bytes_transferred); });
    }
    else
    {
      socket().async_write_some(boost::asio::buffer(itsResponseString),
                                [me = shared_from_this()](const boost::system::error_code& err,
                                                          std::size_t bytes_transferred)
                                { me->writeRegularReply(err, bytes_transferred); });
    }
  }
  catch (...)
  {
    Fmi::Exception ex(BCP, "Operation failed! AsyncConnection::startRegularReply aborted", nullptr);
    std::cerr << ex.getStackTrace();
    // std::cerr << "Operation failed! AsyncConnection::startRegularReply aborted\n";
  }
}

// Sets common server-based headers
void AsyncConnection::setServerHeaders()
{
  try
  {
    // Put additional server-based headers here
    itsResponse->setHeader("Server", "SmartMet Server (" __TIME__ " " __DATE__ ")");
    // Keep the request headers the plugin itself declared the response to vary on
    auto vary = itsResponse->getHeader("Vary");
    if (!vary || vary->empty())
      itsResponse->setHeader("Vary", "Accept-Encoding");
    else if (!boost::algorithm::icontains(*vary, "Accept-Encoding"))
      itsResponse->setHeader("Vary", *vary + ", Accept-Encoding");
    itsResponse->setHeader("Date", makeDateString());

    setConnectionHeaders();
    appendStaleDirectives();
  }
  catch (...)
  {
    std::cerr << "Operation failed! AsyncConnection::setServerHeaders aborted\n";
  }
}

// Negotiates the persistence of the connection, see the comments below
void AsyncConnection::setConnectionHeaders()
{
  // --- Persistent connection (keep-alive) negotiation --------------------------
  //
  // The reply is sent in the client's own HTTP version, because the two versions
  // disagree on what a missing Connection header means:
  //
  //   HTTP/1.1  Connections are persistent by default (RFC 9112 9.3). Only the end
  //             of persistence has to be announced, with "Connection: close". The
  //             response version matters: answering an HTTP/1.1 request with an
  //             HTTP/1.0 status line would make the client assume a non-persistent
  //             connection no matter what we do with the headers.
  //
  //   HTTP/1.0  Has no persistent connections at all; keep-alive is an extension
  //             (RFC 1945 appendix D.1.1). The client asks for it with
  //             "Connection: keep-alive" and the server MUST echo the same header
  //             to confirm, otherwise the client reads the body until EOF and
  //             would hang on our reused socket.
  //
  // A chunked response is HTTP/1.1 by definition (Spine forces the version when a
  // stream of unknown length is set as the content), so its version is left alone.
  // Chunked transfer encoding does not exist in HTTP/1.0, so an HTTP/1.0 client
  // cannot be given a reusable connection in that case.
  if (itsResponse->getChunked())
  {
    if (itsResponseVersion != "1.1")
      itsKeepAlive = false;
  }
  else
  {
    itsResponse->setVersion(itsResponseVersion);
  }

  // A plugin may veto the reuse of the connection on its own terms
  auto connectionHeader = itsResponse->getHeader("Connection");
  if (connectionHeader && hasHeaderToken(*connectionHeader, "close"))
    itsKeepAlive = false;

  if (!itsKeepAlive)
  {
    itsResponse->setHeader("Connection", "close");
    itsResponse->removeHeader("Keep-Alive");
  }
  else if (itsResponseVersion == "1.1")
  {
    // Persistence is the default, saying so would only waste bytes
    itsResponse->removeHeader("Connection");
    itsResponse->removeHeader("Keep-Alive");
  }
  else
  {
    itsResponse->setHeader("Connection", "keep-alive");

    // The Keep-Alive header is informational: it tells an HTTP/1.0 client how long the
    // socket will be held and how many more requests it may still send. "max" is left
    // out entirely when the number of requests is unlimited, since "max=0" would read
    // as "no more requests allowed".
    std::string keepAlive = "timeout=" + Fmi::to_string(itsKeepAliveTimeout);
    if (itsMaxKeepAliveRequests > 0)
      keepAlive += ", max=" + Fmi::to_string(itsMaxKeepAliveRequests - itsRequestCount);
    itsResponse->setHeader("Keep-Alive", keepAlive);
  }
}

// Adds the server-wide stale-* directives to cacheable responses
void AsyncConnection::appendStaleDirectives()
{
  // Append stale-while-revalidate and stale-if-error to cacheable responses.
  //
  // Why here rather than in each individual plugin:
  //
  //   This method is the single post-plugin hook that runs on every response before it is
  //   written to the socket. Plugins (~10 of them) already independently construct their
  //   Cache-Control header with a plugin-specific max-age, but none of them add the stale
  //   directives because those values are a server-level policy concern, not a
  //   data-product concern.  Adding the directives here means:
  //
  //   1. One code change covers all existing plugins and every future plugin automatically.
  //   2. The stale durations are tuned server-wide in smartmet.conf alongside other
  //      server-level knobs (timeout, compress, etc.), keeping operator config cohesive.
  //   3. The frontend plugin's ResponseCache stores Cache-Control verbatim and replays it
  //      on cache hits, so the stale directives propagate to CDN/browser caches with no
  //      extra code.
  //
  // Guard: only touch headers that already carry "max-age" (i.e. genuinely cacheable
  // responses).  Responses with "no-cache" or no Cache-Control header at all are left
  // unchanged.  A plugin that needs different stale values can set its own stale-*
  // directives before returning; the second guard prevents double-appending.
  //
  // Rationale for default values (configurable via smartmet.conf):
  //   stalewhilerevalidate = 60     -- serve at most 60 s stale while fetching fresh data
  //   staleiferror         = 86400  -- serve up to 24 h stale when the backend is down
  //
  const auto& opts = itsReactor.getOptions();
  if (opts.staleWhileRevalidate > 0 || opts.staleIfError > 0)
  {
    auto cc = itsResponse->getHeader("Cache-Control");
    if (cc && cc->find("max-age") != std::string::npos && cc->find("stale-") == std::string::npos)
    {
      std::string updated = *cc;
      if (opts.staleWhileRevalidate > 0)
        updated += ", stale-while-revalidate=" + std::to_string(opts.staleWhileRevalidate);
      if (opts.staleIfError > 0)
        updated += ", stale-if-error=" + std::to_string(opts.staleIfError);
      itsResponse->setHeader("Cache-Control", updated);
    }
  }
}

void AsyncConnection::sendStockReply(const SmartMet::Spine::HTTP::Status theStatus)
{
  try
  {
    itsResponse->setStatus(theStatus, true);
    itsResponse->setHeader(
        "Content-Length",
        std::to_string(static_cast<long long unsigned int>(itsResponse->getContentLength())));
    setServerHeaders();  // Set the rest of server headers

    sendSimpleReply();
  }
  catch (...)
  {
    std::cerr << "Operation failed! AsyncConnection::sendStockReply aborted\n";
  }
}

void AsyncConnection::rejectRequest(const SmartMet::Spine::HTTP::Status theStatus)
{
  // Logged first: sending the reply may recycle the connection for the next
  // request, after which there is nothing left to tell what was rejected.
  logRejectedRequest(theStatus);
  sendStockReply(theStatus);
}

// ----------------------------------------------------------------------
/*!
 * \brief Write a request rejected by the server to the access log of its handler
 *
 * The access logs are written by the handlers, and a request the server turns
 * down by itself never reaches one. The request may not even be parseable, so
 * when there is no parsed request the method, the target and the client are
 * read from the raw buffer as far as they can be made out.
 */
// ----------------------------------------------------------------------

void AsyncConnection::logRejectedRequest(const SmartMet::Spine::HTTP::Status theStatus)
{
  try
  {
    // Long enough to identify the request. The target of a request rejected
    // for its size is by definition a long one.
    const std::size_t maxLoggedTarget = 1024;

    std::string uri;
    std::string ip;
    std::string method;
    std::string version;
    SmartMet::Spine::HandlerView* handlerView = nullptr;

    if (!itsRequest->getResource().empty())
    {
      // The request was parsed before it was rejected
      uri = itsRequest->getURI();
      ip = itsRequest->getClientIP();
      method = (itsHeadRequest ? "HEAD" : itsRequest->getMethodString());
      version = itsRequest->getVersion();
      handlerView = itsReactor.getHandlerView(*itsRequest);
    }
    else
    {
      const auto line = peekRequestLine(itsBuffer);
      if (line.target.empty())
        return;  // Nothing to tell which handler the request was for

      uri = line.target;
      method = line.method;
      version = line.version;

      boost::system::error_code err;
      const auto endpoint = socket().remote_endpoint(err);
      if (!err)
      {
        ip = endpoint.address().to_string();
        if (itsServer != nullptr)
          ip = SmartMet::Spine::IPFilter::resolveClientIP(
              ip, peekHeader(itsBuffer, "x-forwarded-for"), itsServer->getTrustedProxies());
      }

      SmartMet::Spine::HTTP::Request request;
      request.setResource(uri.substr(0, uri.find('?')));
      handlerView = itsReactor.getHandlerView(request);
    }

    if (handlerView == nullptr)
      return;

    if (uri.size() > maxLoggedTarget)
      uri = uri.substr(0, maxLoggedTarget) + "...";

    // The stock reply has not been built yet, set it to learn its size
    itsResponse->setStatus(theStatus, true);

    handlerView->logRejectedRequest(uri,
                                    ip.empty() ? "-" : ip,
                                    method,
                                    version.empty() ? itsResponseVersion : version,
                                    theStatus,
                                    itsResponse->getContentLength());
  }
  catch (...)
  {
    // Failing to log must not prevent the reply from being sent
    Fmi::Exception ex(
        BCP, "Operation failed! AsyncConnection::logRejectedRequest aborted", nullptr);
    std::cerr << ex.getStackTrace();
  }
}

void AsyncConnection::sendSimpleReply()
{
  try
  {
    boost::system::error_code err;

    auto headerbuffer = itsResponse->headersToBuffer();
    if (itsEncryptionEnabled)
      boost::asio::write(itsSocket, headerbuffer, err);
    else
      boost::asio::write(socket(), headerbuffer, err);

    // A HEAD response has no content, the client would take it for the next response
    if (!err && !itsHeadRequest)
    {
      auto contentbuffer = itsResponse->contentToBuffer();
      if (itsEncryptionEnabled)
        boost::asio::write(itsSocket, contentbuffer, err);
      else
        boost::asio::write(socket(), contentbuffer, err);
    }

    itsFinalStatus = err;

    if (err)
      itsKeepAlive = false;  // The socket is not usable for another request

    if (itsKeepAlive)
    {
      // Stock replies are fully framed by their Content-Length header, so the client
      // knows where this response ends and the connection can serve another request.
      finishResponse();
      return;
    }

    // Shutdown immediately to avoid lingering CLOSE_WAIT sockets
    closeSocket();
  }
  catch (...)
  {
    std::cerr << "Operation failed! AsyncConnection::sendStockReply aborted\n";
  }
}

// Give up on a response whose headers have already been sent. A status can no longer be
// reported, closing the connection shows the client that the body is incomplete.
void AsyncConnection::abortStream(const std::string& theReason)
{
  reportInfo(theReason + ", aborting the streamed response");
  itsKeepAlive = false;
  closeSocket();
  finalizeStreamLogging();
  notifyBackendFinished(itsResponse->getStreamingStatus());
}

void AsyncConnection::scheduleChunkGetter()
{
  try
  {
    bool scheduled = false;
    // Put the chunk getter function in the appropriate pool

    if (itsAdminQuery)
    {
      scheduled = itsAdminExecutor.schedule([me = shared_from_this()]() { me->getNextChunk(); });
    }
    else if (itsQueryIsFast)
    {
      scheduled = itsFastExecutor.schedule([me = shared_from_this()]() { me->getNextChunk(); });
    }
    else
    {
      scheduled = itsSlowExecutor.schedule([me = shared_from_this()]() { me->getNextChunk(); });
    }

    if (!scheduled)
      abortStream("Request queue was full");
  }
  catch (...)
  {
    Fmi::Exception ex(
        BCP, "Operation failed! AsyncConnection::scheduleChunkGetter aborted", nullptr);
    std::cerr << ex.getStackTrace();
    // std::cerr << "Operation failed! AsyncConnection::scheduleChunkGetter aborted\n";
  }
}

void AsyncConnection::scheduleChunkedChunkGetter()
{
  try
  {
    bool scheduled = false;
    // Put the chunk getter function in the appropriate pool
    if (itsAdminQuery)
    {
      scheduled =
          itsAdminExecutor.schedule([me = shared_from_this()]() { me->getNextChunkedChunk(); });
    }
    else if (itsQueryIsFast)
    {
      scheduled =
          itsFastExecutor.schedule([me = shared_from_this()]() { me->getNextChunkedChunk(); });
    }
    else
    {
      scheduled =
          itsSlowExecutor.schedule([me = shared_from_this()]() { me->getNextChunkedChunk(); });
    }

    if (!scheduled)
      abortStream("Request queue was full");
  }
  catch (...)
  {
    Fmi::Exception ex(
        BCP, "Operation failed! AsyncConnection::scheduleChunkedChunkGetter aborted", nullptr);
    std::cerr << ex.getStackTrace();
    // std::cerr << "Operation failed! AsyncConnection::scheduleChunkedChunkGetter aborted\n";
  }
}

}  // namespace Server
}  // namespace SmartMet
