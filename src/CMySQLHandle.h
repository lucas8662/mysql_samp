#pragma once
#ifndef INC_CMYSQLHANDLE_H
#define INC_CMYSQLHANDLE_H


#include <atomic>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include "CMySQLConnection.h"

class CQueryQueue;

using std::string;
using std::unordered_map;
using std::set;


class CMySQLQuery;
class CMySQLResult;


#define ERROR_INVALID_CONNECTION_HANDLE(function, id) \
	CLog::Get()->LogFunction(LOG_ERROR, function, "invalid connection handle (id: %d)", id)


class CMySQLHandle 
{
public:
	//returns main MySQL connection
	inline CMySQLConnection *GetMainConnection() const 
	{
		return m_MainConnection;
	}
	void ExecuteOnConnections(const std::function<void (CMySQLConnection *)> &func);
	//takes ownership; on failure the query is discarded. use_pool queries go
	//to the pool's shared queue, or to the threaded connection (in order)
	//when the handle has no pool.
	bool QueueQuery(std::unique_ptr<CMySQLQuery> query, bool use_pool = false);


	//checks if handle exists by id
	static inline bool IsValid(unsigned int id) 
	{
		return (SQLHandle.find(id) != SQLHandle.end());
	}

	//fabric function
	static CMySQLHandle *Create(string host, string user, string pass, string db, size_t port, size_t pool_size, bool reconnect, const CMySQLTLSOptions& tls = CMySQLTLSOptions());
	//delete function, call this instead of delete operator!
	void Destroy();
	std::weak_ptr<void> GetLifetime() const { return m_Lifetime; }
	//returns MySQL handle by id
	static inline CMySQLHandle *GetHandle(unsigned int cid) 
	{
		return SQLHandle.at(cid);
	}
	//returns connection id
	inline unsigned int GetID() const 
	{
		return m_MyID;
	}
	//returns number of unprocessed queries
	inline unsigned int GetUnprocessedQueryCount() const 
	{
		return m_QueryCounter;
	}

	void SetActiveResult(CMySQLResult *result);
	

	unsigned int SaveActiveResult();
	bool DeleteSavedResult(unsigned int resultid);
	bool SetActiveResult(unsigned int resultid);
	inline bool IsValidResult(unsigned int resultid)
	{
		return (resultid != 0 && m_SavedResults.find(resultid) != m_SavedResults.end());
	}
	inline CMySQLResult *GetActiveResult() 
	{
		return m_ActiveResult;
	}
	inline bool IsActiveResultSaved() const 
	{
		return m_ActiveResultID > 0 ? true : false;
	}

	inline void DecreaseQueryCounter()
	{
		m_QueryCounter--;
	}

	static void ClearAll();

	static inline CMySQLHandle *GetActiveHandle()
	{
		return ActiveHandle;
	}
	// Detaches the active cache without freeing it: an unsaved callback
	// result is still released by CCallback once the callback returns.
	static inline void UnsetActiveHandle()
	{
		ActiveHandle = NULL;
	}

	friend struct TestAccess; //tests/TestAccess.h
private:
	std::shared_ptr<void> m_Lifetime = std::make_shared<int>(0);
	CMySQLHandle(unsigned int id);
	~CMySQLHandle();


	static CMySQLHandle *ActiveHandle;
	static unordered_map<unsigned int, CMySQLHandle *> SQLHandle;


	std::atomic<unsigned int> m_QueryCounter;

	unordered_map<unsigned int, CMySQLResult*> m_SavedResults;

	CMySQLResult *m_ActiveResult;
	unsigned int m_ActiveResultID; //ID of stored result; 0 if not stored yet
	unsigned int m_NextResultID; //where the search for a free saved-result ID starts

	unsigned int m_MyID;

	// Declared before the connections that consume them; the destructor
	// stops every connection before releasing the queues.
	std::unique_ptr<CQueryQueue> m_ThreadQueue; //single consumer: strict FIFO
	std::unique_ptr<CQueryQueue> m_PoolQueue; //shared by every pool connection
	bool m_WarnedNoPool; //pquery fallback is logged once per handle

	CMySQLConnection *m_MainConnection; //only used in main thread
	CMySQLConnection *m_ThreadConnection; //for normal threaded queries
	set<CMySQLConnection *> m_ConnectionPool;
};


struct CMySQLOptions
{
	CMySQLOptions() :
		DuplicateConnections(false),
		Log_TruncateData(true),
		MultiStatements(false)
	{}
	bool DuplicateConnections;
	bool Log_TruncateData;
	bool MultiStatements; //applies to connections created afterwards
};
extern struct CMySQLOptions MySQLOptions;


enum E_DATATYPE
{
	DATATYPE_INT,
	DATATYPE_FLOAT,
	DATATYPE_STRING
};

enum E_MYSQL_OPTION	
{
	DUPLICATE_CONNECTIONS,
	LOG_TRUNCATE_DATA,
	MULTI_STATEMENTS
};


#endif // INC_CMYSQLHANDLE_H
