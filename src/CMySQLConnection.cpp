#include "CMySQLConnection.h"
#include "CMySQLQuery.h"
#include "CQueryQueue.h"
#include "CMySQLResult.h"
#include "CCallback.h"
#include "CLog.h"
#include <cstdlib>
#include <cstring>

namespace chrono = std::chrono;

// Connector/C client error codes for a dead connection (errmsg.h).
static const unsigned int ERROR_SERVER_GONE = 2006; // CR_SERVER_GONE_ERROR
static const unsigned int ERROR_SERVER_LOST = 2013; // CR_SERVER_LOST

// Background reconnect backoff for threaded connections.
static const unsigned int RECONNECT_DELAY_MIN_MS = 1000;
static const unsigned int RECONNECT_DELAY_MAX_MS = 30000;
// Upper bound for a single connection attempt, so a dead host does not block
// the query thread (or the server thread for the main connection) for minutes.
static const unsigned int CONNECT_TIMEOUT_SECONDS = 10;
// Safety net only: producers wake the thread explicitly.
static const unsigned int IDLE_WAIT_MS = 500;

static double Milliseconds(chrono::steady_clock::duration duration)
{
	return chrono::duration<double, std::milli>(duration).count();
}


CMySQLConnection *CMySQLConnection::Create(string &host, string &user, string &passwd, string &db, size_t port, bool auto_reconnect, CQueryQueue *queue /*= nullptr*/, const CMySQLTLSOptions& tls, const string &name)
{
	return new CMySQLConnection(host, user, passwd, db, port, auto_reconnect, queue, tls, name);
}

void CMySQLConnection::Destroy()
{
	delete this;
}

CMySQLConnection::CMySQLConnection(string &host, string &user, string &passw, string &db, size_t port, bool auto_reconnect, CQueryQueue *queue, const CMySQLTLSOptions& tls, const string &name)
	: 
	m_QueryThreadRunning(true),
	m_Queue(queue),
	m_Name(name),

	m_ConnectRequested(false),
	m_ReconnectDelayMs(RECONNECT_DELAY_MIN_MS),

	m_Host(host),
	m_User(user),
	m_Passw(passw),
	m_Database(db),
	m_Port(port),

	m_IsConnected(false),
	m_AutoReconnect(auto_reconnect),
	m_TLS(tls),

	m_Connection(NULL)
{
	if(m_Queue != NULL)
		m_QueryThread = std::thread(&CMySQLConnection::ProcessQueries, this);
}

CMySQLConnection::~CMySQLConnection()
{
	if(m_QueryThread.joinable())
	{
		// Do not leave queued work running against a connection that is about to
		// disappear.  The old path queued Disconnect(), then destroyed this
		// object immediately, which left the worker with a dangling pointer.
		m_QueryThreadRunning = false;
		WakeUp();
		m_QueryThread.join();
		// Queries still queued belong to the handle's queue, which may be
		// shared with other pool connections; the handle discards them once
		// all of its connections are gone.
	}

	if (m_Connection != NULL)
	{
		mysql_close(m_Connection);
		m_Connection = NULL;
		m_IsConnected = false;
	}
}

bool CMySQLConnection::Connect()
{
	if(MustQueue()) //not in query thread and threaded: queue
	{
		QueueFunction([this] { return Connect(); });
	}
	else //in query thread or unthreaded: execute
	{
		CLog::Get()->LogFunction(LOG_DEBUG, LogName("Connect").c_str(), "establishing connection to database...");

		// A failed mysql_real_connect() frees the connector's options and
		// recreates their extension with zeroed defaults (including max_columns).
		// Reusing that MYSQL would let the next connection succeed but reject
		// every SELECT with error 5027. Keep the failed handle for mysql_errno /
		// mysql_error until the next attempt, then initialize a fresh one.
		if (!m_IsConnected && m_Connection != NULL)
		{
			mysql_close(m_Connection);
			m_Connection = NULL;
		}

		if (m_Connection == NULL)
		{
			m_Connection = mysql_init(NULL);
			if (m_Connection == NULL)
				CLog::Get()->LogFunction(LOG_ERROR, LogName("Connect").c_str(), "MySQL initialization failed");
		}
		if (m_Connection == NULL)
			return false;

		m_ConnectRequested = true;

		// Apply connection options to the freshly initialized handle on retries.
		unsigned int connectTimeout = CONNECT_TIMEOUT_SECONDS;
		mysql_options(m_Connection, MYSQL_OPT_CONNECT_TIMEOUT, &connectTimeout);

		// Connector/C can retain SSL options from its defaults.  R39's normal
		// mysql_connect must remain a plain connection; TLS is only mandatory
		// when the caller opted in through mysql_connect_ssl or mysql.ini.
		my_bool requireTls = m_TLS.Enabled ? 1 : 0;
		my_bool verifyTlsCertificate = m_TLS.Enabled ? 1 : 0;
		mysql_options(m_Connection, MYSQL_OPT_SSL_ENFORCE, &requireTls);
		mysql_options(m_Connection, MYSQL_OPT_SSL_VERIFY_SERVER_CERT, &verifyTlsCertificate);

		if (!m_IsConnected && m_TLS.Enabled)
		{
			const int tlsResult = mysql_ssl_set(
				m_Connection,
				m_TLS.KeyFile.empty() ? NULL : m_TLS.KeyFile.c_str(),
				m_TLS.CertFile.empty() ? NULL : m_TLS.CertFile.c_str(),
				m_TLS.CAFile.empty() ? NULL : m_TLS.CAFile.c_str(),
				m_TLS.CAPath.empty() ? NULL : m_TLS.CAPath.c_str(),
				m_TLS.Cipher.empty() ? NULL : m_TLS.Cipher.c_str());
			if (tlsResult != 0)
			{
				CLog::Get()->LogFunction(LOG_ERROR, LogName("Connect").c_str(), "unable to configure TLS: %s", mysql_error(m_Connection));
				return false;
			}
		}

		if (!m_IsConnected && !mysql_real_connect(m_Connection, m_Host.c_str(), m_User.c_str(), m_Passw.c_str(), m_Database.c_str(), m_Port, NULL, CLIENT_MULTI_RESULTS | (m_TLS.Enabled ? CLIENT_SSL : 0) | (m_TLS.MultiStatements ? CLIENT_MULTI_STATEMENTS : 0)))
		{
			CLog::Get()->LogFunction(LOG_ERROR, LogName("Connect").c_str(), "(error #%d) %s", mysql_errno(m_Connection), mysql_error(m_Connection));

			m_IsConnected = false;
			ScheduleReconnect(true);
		}
		else
		{
			CLog::Get()->LogFunction(LOG_DEBUG, LogName("Connect").c_str(), "connection was successful");

			my_bool reconnect = m_AutoReconnect;
			mysql_options(m_Connection, MYSQL_OPT_RECONNECT, &reconnect);
			CLog::Get()->LogFunction(LOG_DEBUG, LogName("Connect").c_str(), "auto-reconnect has been %s", m_AutoReconnect == true ? "enabled" : "disabled");

			m_IsConnected = true;
			ScheduleReconnect(false);
		}
	}
	return true;
}

bool CMySQLConnection::Disconnect()
{
	if(MustQueue()) //not in query thread and threaded: queue
	{
		QueueFunction([this] { return Disconnect(); });
	}
	else //in query thread or unthreaded: execute
	{
		// An explicit disconnect stops the background reconnect attempts.
		m_ConnectRequested = false;

		if (m_Connection == NULL || m_IsConnected == false)
			CLog::Get()->LogFunction(LOG_WARNING, LogName("Disconnect").c_str(), "no connection available");
		else
		{
			m_IsConnected = false;
			mysql_close(m_Connection);
			m_Connection = NULL;
			CLog::Get()->LogFunction(LOG_DEBUG, LogName("Disconnect").c_str(), "connection was closed");
		}
	}
	return true;
}

bool CMySQLConnection::Reconnect()
{
	if(MustQueue()) //not in query thread and threaded: queue
	{
		// Queued as one job: queuing Disconnect and Connect separately allowed a
		// deferred Disconnect to run after Connect and leave the link closed.
		QueueFunction([this] { return Reconnect(); });
	}
	else //in query thread or unthreaded: execute
	{
		if (m_IsConnected)
			Disconnect();
		Connect();
	}
	return true;
}

bool CMySQLConnection::EscapeString(const char *src, string &dest)
{
	dest.clear();
	if (src != NULL && m_IsConnected && m_Connection != NULL)
	{
		const size_t src_len = strlen(src);
		char *tmpEscapedStr = static_cast<char *>(malloc((src_len * 2 + 1) * sizeof(char)));
		if (tmpEscapedStr == NULL) return false;

		const unsigned long length = mysql_real_escape_string(m_Connection, tmpEscapedStr, src, src_len);
		if (length > src_len * 2) { free(tmpEscapedStr); return false; }
		dest.assign(tmpEscapedStr, length);

		free(tmpEscapedStr);
		return true;
	}
	return false;
}

bool CMySQLConnection::SetCharset(string charset)
{
	if(MustQueue()) //not in query thread and threaded: queue
	{
		QueueFunction([this, charset] { return SetCharset(charset); });
	}
	else //in query thread or unthreaded: execute
	{
		CLog::Get()->LogFunction(LOG_DEBUG, LogName("SetCharset").c_str(), "setting charset \"%s\"", charset.c_str());
		if (m_IsConnected && !charset.empty())
		{
			int error = mysql_set_character_set(m_Connection, charset.c_str());
			if (error == 0)
				CLog::Get()->LogFunction(LOG_DEBUG, LogName("SetCharset").c_str(), "charset \"%s\" has been set", charset.c_str());
			else
				CLog::Get()->LogFunction(LOG_ERROR, LogName("SetCharset").c_str(), "error %d: %s", error, mysql_error(m_Connection));
		}
		else
			CLog::Get()->LogFunction(LOG_ERROR, LogName("SetCharset").c_str(), "invalid charset (\"%s\") or not connected", charset.c_str());
	}
	return true;
}

void CMySQLConnection::QueueFunction(std::function<bool()> func)
{
	{
		std::lock_guard<std::mutex> lockguard(m_FuncQueueMtx);
		m_FuncQueue.push(std::move(func));
	}
	WakeUp();
}

void CMySQLConnection::WakeUp()
{
	// The query thread only ever sleeps on its queue's condition variable.
	if (m_Queue != NULL)
		m_Queue->Notify();
}

bool CMySQLConnection::HasPendingFunctions()
{
	std::lock_guard<std::mutex> lockguard(m_FuncQueueMtx);
	return !m_FuncQueue.empty();
}

bool CMySQLConnection::HasPendingWork(bool has_queries)
{
	return !m_QueryThreadRunning
		|| HasPendingFunctions()
		|| (m_IsConnected && has_queries);
}

void CMySQLConnection::ScheduleReconnect(bool failed)
{
	if (!failed)
	{
		m_ReconnectDelayMs = RECONNECT_DELAY_MIN_MS;
		return;
	}

	m_NextReconnect = chrono::steady_clock::now() + chrono::milliseconds(m_ReconnectDelayMs);
	if (m_QueryThread.joinable() && m_AutoReconnect)
		CLog::Get()->LogFunction(LOG_WARNING, LogName("Connect").c_str(), "retrying connection in %u ms", m_ReconnectDelayMs);

	m_ReconnectDelayMs *= 2;
	if (m_ReconnectDelayMs > RECONNECT_DELAY_MAX_MS)
		m_ReconnectDelayMs = RECONNECT_DELAY_MAX_MS;
}

void CMySQLConnection::ProcessQueries()
{
	mysql_thread_init();
	while(m_QueryThreadRunning)
	{
		std::queue<std::function<bool()> > functions;
		{
			std::lock_guard<std::mutex> lockguard(m_FuncQueueMtx);
			functions.swap(m_FuncQueue);
		}
		while (!functions.empty())
		{
			functions.front()();
			functions.pop();
		}

		// Keep retrying in the background when the server was unreachable at
		// startup or a reconnect failed; queued queries wait instead of stalling
		// forever.
		const bool wantsReconnect = !m_IsConnected && m_AutoReconnect && m_ConnectRequested;
		if (wantsReconnect && chrono::steady_clock::now() >= m_NextReconnect)
		{
			CLog::Get()->LogFunction(LOG_WARNING, LogName("ProcessQueries").c_str(), "not connected, trying to reconnect...");
			Connect();
		}

		// Stop between queries when a job for this connection arrives
		// (charset, reconnect), so it is not delayed until the shared queue
		// runs dry.
		while(m_QueryThreadRunning && m_IsConnected && !HasPendingFunctions())
		{
			std::unique_ptr<CMySQLQuery> query = m_Queue->TryPop();
			if (!query)
				break;
			const bool trace = CLog::Get()->IsLogLevel(LOG_DEBUG);
			query->Trace.Started = chrono::steady_clock::now();
			if (trace)
				CLog::Get()->LogFunction(LOG_DEBUG, LogName("ProcessQueries").c_str(), "%s started after %.3f ms in queue",
					query->Tag().c_str(), Milliseconds(query->Trace.Started - query->Trace.Queued));

			const bool succeeded = query->Execute(m_Connection);
			query->Trace.Finished = chrono::steady_clock::now();
			if (trace)
				CLog::Get()->LogFunction(LOG_DEBUG, LogName("ProcessQueries").c_str(), "%s %s in %.3f ms (%.3f ms since queued)",
					query->Tag().c_str(), succeeded ? "finished" : "failed",
					Milliseconds(query->Trace.Finished - query->Trace.Started),
					Milliseconds(query->Trace.Finished - query->Trace.Queued));

			if(succeeded == false)
			{
				const unsigned int error = mysql_errno(m_Connection);
				if (m_AutoReconnect && (error == ERROR_SERVER_GONE || error == ERROR_SERVER_LOST))
				{
					CLog::Get()->LogFunction(LOG_WARNING, LogName("ProcessQueries").c_str(), "lost connection, reconnecting...");
					Reconnect();
				}
			}
			CCallback::Get()->QueueQuery(std::move(query));
		}

		unsigned int waitMs = IDLE_WAIT_MS;
		if (!m_IsConnected && m_AutoReconnect && m_ConnectRequested)
		{
			const chrono::steady_clock::time_point now = chrono::steady_clock::now();
			if (m_NextReconnect <= now)
				waitMs = 0;
			else
			{
				const long long untilReconnect = chrono::duration_cast<chrono::milliseconds>(m_NextReconnect - now).count() + 1;
				if (untilReconnect < waitMs)
					waitMs = static_cast<unsigned int>(untilReconnect);
			}
		}

		if (waitMs > 0)
		{
			m_Queue->WaitFor(chrono::milliseconds(waitMs),
				[this](bool has_queries) { return HasPendingWork(has_queries); });
		}
	}
	mysql_thread_end();
}
