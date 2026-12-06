#pragma once
#ifndef INC_CMYSQLRESULT_H
#define INC_CMYSQLRESULT_H


#include <vector>
#include <string>

using std::vector;
using std::string;

#ifdef WIN32
	#include <WinSock2.h>
	#include <mysql.h>
#else
	#include <mysql.h>
#endif
#include "CLog.h"


class CMySQLResult 
{
public:
	friend class CMySQLQuery;


	inline my_ulonglong GetRowCount() const 
	{
		return m_Rows;
	}

	inline unsigned int GetFieldCount() const 
	{
		return m_Fields;
	}

	const char *GetFieldName(unsigned int idx);
	const char *GetRowData(unsigned int row, unsigned int fieldidx);
	const char *GetRowDataByName(unsigned int row, const char *field);

	// Unlike GetRowData, these tell an invalid row/field apart from a SQL
	// NULL: they return false only for a bad index or unknown field name,
	// and set data to NULL for a NULL value.
	bool GetValue(unsigned int row, unsigned int fieldidx, const char *&data) const;
	bool GetValueByName(unsigned int row, const char *field, const char *&data) const;
	bool GetFieldType(unsigned int fieldidx, enum_field_types &type) const;


	inline my_ulonglong InsertID() const 
	{
		return m_InsertID;
	}

	inline my_ulonglong AffectedRows() const 
	{
		return m_AffectedRows;
	}

	inline unsigned int WarningCount() const 
	{
		return m_WarningCount;
	}


	inline unsigned int GetQueryExecutionTime(unsigned int unit) const
	{
		return m_ExecTime[unit];
	}

	inline const string &GetQueryString() const
	{
		return m_Query;
	}


	// A query with several statements (or a CALL) produces several results.
	// The first one owns the others and is what gets cached, saved and
	// deleted; Selected() is the one the cache natives currently read.
	inline size_t GetResultCount() const
	{
		return 1 + m_Extra.size();
	}
	bool SelectResult(size_t index);
	inline CMySQLResult *Selected()
	{
		return m_Selected == 0 ? this : m_Extra[m_Selected - 1];
	}
	CMySQLResult *GetResult(size_t index);
	void AppendResult(CMySQLResult *result);

	CMySQLResult();
	~CMySQLResult();
	CMySQLResult(const CMySQLResult &) = delete;
	CMySQLResult &operator=(const CMySQLResult &) = delete;
	friend struct TestAccess; //tests/TestAccess.h
private:

	unsigned int m_Fields;
	my_ulonglong m_Rows;

	char ***m_Data;
	vector<string> m_FieldNames;
	vector<enum_field_types> m_FieldTypes;

	my_ulonglong 
		m_InsertID, 
		m_AffectedRows;

	unsigned int m_WarningCount;

	string m_Query;
	unsigned int m_ExecTime[2];

	vector<CMySQLResult *> m_Extra;
	size_t m_Selected;
};

enum E_EXECTIME_UNIT
{
	UNIT_MILLISECONDS,
	UNIT_MICROSECONDS
};


#endif // INC_CMYSQLRESULT_H
