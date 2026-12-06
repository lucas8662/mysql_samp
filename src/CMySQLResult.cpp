#include <cstring>

#include "CLog.h"
#include "CMySQLResult.h"
#include "CMySQLHandle.h"
#include <cstdlib>


const char *CMySQLResult::GetFieldName(unsigned int idx)
{
	if (idx < m_Fields) 
	{
		CLog::Get()->LogFunction(LOG_DEBUG, "CMySQLResult::GetFieldName", "index: '%d', name: \"%s\"", idx, m_FieldNames.at(idx).c_str());
		return m_FieldNames.at(idx).c_str();
	}
	else
	{
		CLog::Get()->LogFunction(LOG_WARNING, "CMySQLResult::GetFieldName", "invalid field index ('%d') (Query: \"%s\")", idx, m_Query.c_str());
		return NULL;
	}
}

const char *CMySQLResult::GetRowData(unsigned int row, unsigned int fieldidx)
{
	if(row < m_Rows && fieldidx < m_Fields) 
	{
		if(CLog::Get()->IsLogLevel(LOG_DEBUG)) 
		{
			string ShortenDest(m_Data[row][fieldidx] != NULL ? m_Data[row][fieldidx] : "NULL");
			if (MySQLOptions.Log_TruncateData && ShortenDest.length() > 1024)
				ShortenDest.resize(1024);
			CLog::Get()->LogFunction(LOG_DEBUG, "CMySQLResult::GetRowData", "row: '%d', field: '%d', data: \"%s\"", row, fieldidx, ShortenDest.c_str());
			
		}

		return m_Data[row][fieldidx];
	}
	else
	{
		CLog::Get()->LogFunction(LOG_WARNING, "CMySQLResult::GetRowData", "invalid row ('%d') or field index ('%d') (Query: \"%s\")", row, fieldidx, m_Query.c_str());
		return NULL;
	}
}

const char *CMySQLResult::GetRowDataByName(unsigned int row, const char *field) 
{
	if(row >= m_Rows || m_Fields == 0)
	{
		CLog::Get()->LogFunction(LOG_ERROR, "CMySQLResult::GetRowDataByName()", "invalid row index ('%d') (Query: \"%s\")", row, m_Query.c_str());
		return NULL;
	}
	
	if(field == NULL)
	{
		CLog::Get()->LogFunction(LOG_ERROR, "CMySQLResult::GetRowDataByName()", "empty field name specified (Query: \"%s\")", m_Query.c_str());
		return NULL;
	}

	for(unsigned int i = 0; i < m_Fields; ++i) 
	{
		if(::strcmp(m_FieldNames.at(i).c_str(), field) == 0) 
		{
			if(CLog::Get()->IsLogLevel(LOG_DEBUG)) 
			{
				string ShortenDest(m_Data[row][i] != NULL ? m_Data[row][i] : "NULL");
				if (MySQLOptions.Log_TruncateData && ShortenDest.length() > 1024)
					ShortenDest.resize(1024);
				CLog::Get()->LogFunction(LOG_DEBUG, "CMySQLResult::GetRowDataByName", "row: '%d', field: \"%s\", data: \"%s\"", row, field, ShortenDest.c_str());
			}

			return m_Data[row][i];
		}
	}
	CLog::Get()->LogFunction(LOG_WARNING, "CMySQLResult::GetRowDataByName", "field not found (\"%s\") (Query: \"%s\")", field, m_Query.c_str());
	return NULL;
}

bool CMySQLResult::GetValue(unsigned int row, unsigned int fieldidx, const char *&data) const
{
	if (row >= m_Rows || fieldidx >= m_Fields || m_Data == NULL)
		return false;
	data = m_Data[row][fieldidx];
	return true;
}

bool CMySQLResult::GetValueByName(unsigned int row, const char *field, const char *&data) const
{
	if (field == NULL)
		return false;
	for (unsigned int i = 0; i < m_Fields && i < m_FieldNames.size(); ++i)
		if (m_FieldNames[i] == field)
			return GetValue(row, i, data);
	return false;
}

bool CMySQLResult::GetFieldType(unsigned int fieldidx, enum_field_types &type) const
{
	if (fieldidx >= m_FieldTypes.size())
		return false;
	type = m_FieldTypes[fieldidx];
	return true;
}

bool CMySQLResult::SelectResult(size_t index)
{
	if (index >= GetResultCount())
		return false;
	m_Selected = index;
	return true;
}

CMySQLResult *CMySQLResult::GetResult(size_t index)
{
	if (index >= GetResultCount())
		return NULL;
	return index == 0 ? this : m_Extra[index - 1];
}

void CMySQLResult::AppendResult(CMySQLResult *result)
{
	result->m_Query = m_Query;
	result->m_ExecTime[UNIT_MILLISECONDS] = m_ExecTime[UNIT_MILLISECONDS];
	result->m_ExecTime[UNIT_MICROSECONDS] = m_ExecTime[UNIT_MICROSECONDS];
	m_Extra.push_back(result);
}

CMySQLResult::CMySQLResult() :
	m_Fields(0),
	m_Rows(0),

	m_Data(NULL),

	m_InsertID(0),
	m_AffectedRows(0),
	m_WarningCount(0),
	m_ExecTime{ 0, 0 },
	m_Selected(0)
{
	CLog::Get()->LogFunction(LOG_DEBUG, "CMySQLResult::CMySQLResult()", "constructor called");
}

CMySQLResult::~CMySQLResult() 
{
	if(m_Data != NULL)
		free(m_Data);
	for (CMySQLResult *extra : m_Extra)
		delete extra;

	CLog::Get()->LogFunction(LOG_DEBUG, "CMySQLResult::~CMySQLResult()", "deconstructor called");
}
