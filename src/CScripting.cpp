#include "CScripting.h"
#include "CMySQLHandle.h"
#include "CMySQLResult.h"
#include "CMySQLQuery.h"
#include "CMySQLConnection.h"
#include "CCallback.h"
#include "COrm.h"
#include "CLog.h"

#include "misc.h"
#include "SqlInput.h"
#include "IdAllocator.h"
using SqlInput::Trim;
using SqlInput::ParseUnsigned;

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <fstream>
#include <map>
#include <vector>
#include <cstdlib>

struct CPreparedStatementTemplate
{
	unsigned int ConnectionID;
	string Query;
	vector<CMySQLQuery::s_StatementParameter> Parameters;
};

static std::map<unsigned int, CPreparedStatementTemplate> PreparedStatements;
static unsigned int NextPreparedStatementID = 1;

struct CTransactionTemplate
{
	unsigned int ConnectionID;
	vector<string> Queries;
};

static std::map<unsigned int, CTransactionTemplate> Transactions;
static unsigned int NextTransactionID = 1;

static void ClearTransactions(unsigned int connectionID)
{
	for (std::map<unsigned int, CTransactionTemplate>::iterator it = Transactions.begin(); it != Transactions.end();)
	{
		if (it->second.ConnectionID == connectionID)
			Transactions.erase(it++);
		else
			++it;
	}
}

static void ClearPreparedStatements(unsigned int connectionID)
{
	for (std::map<unsigned int, CPreparedStatementTemplate>::iterator it = PreparedStatements.begin(); it != PreparedStatements.end();)
	{
		if (it->second.ConnectionID == connectionID)
			PreparedStatements.erase(it++);
		else
			++it;
	}
}

static bool ParseBoolean(const string& value, bool& output)
{
	string normalized = Trim(value);
	std::transform(normalized.begin(), normalized.end(), normalized.begin(), ::tolower);
	if (normalized == "1" || normalized == "true" || normalized == "yes" || normalized == "on")
	{
		output = true;
		return true;
	}
	if (normalized == "0" || normalized == "false" || normalized == "no" || normalized == "off")
	{
		output = false;
		return true;
	}
	return false;
}

static bool LoadConnectionFile(const string& path, string& host, string& user, string& database, string& password, size_t& port, bool& autoReconnect, size_t& poolSize, CMySQLTLSOptions& tls, string& error)
{
	std::ifstream file(path.c_str());
	if (!file)
	{
		error = "unable to open connection file";
		return false;
	}

	string line;
	while (std::getline(file, line))
	{
		line = Trim(line);
		if (line.empty() || line[0] == '#' || line[0] == ';')
			continue;
		const size_t separator = line.find('=');
		if (separator == string::npos)
			continue;
		string key = Trim(line.substr(0, separator));
		string value = Trim(line.substr(separator + 1));
		std::transform(key.begin(), key.end(), key.begin(), ::tolower);

		if (key == "hostname" || key == "host") host = value;
		else if (key == "username" || key == "user") user = value;
		else if (key == "database") database = value;
		else if (key == "password") password = value;
		else if (key == "server_port" || key == "port")
		{
			if (!ParseUnsigned(value, port))
			{
				error = "invalid value for " + key;
				return false;
			}
		}
		else if (key == "auto_reconnect")
		{
			if (!ParseBoolean(value, autoReconnect))
			{
				error = "invalid value for " + key;
				return false;
			}
		}
		else if (key == "pool_size")
		{
			if (!ParseUnsigned(value, poolSize))
			{
				error = "invalid value for " + key;
				return false;
			}
		}
		else if (key == "ssl_enable")
		{
			if (!ParseBoolean(value, tls.Enabled))
			{
				error = "invalid value for " + key;
				return false;
			}
		}
		else if (key == "ssl_key_file") tls.KeyFile = value;
		else if (key == "ssl_cert_file") tls.CertFile = value;
		else if (key == "ssl_ca_file") tls.CAFile = value;
		else if (key == "ssl_ca_path") tls.CAPath = value;
		else if (key == "ssl_cipher") tls.Cipher = value;
		else if (key == "multi_statements")
		{
			if (!ParseBoolean(value, tls.MultiStatements))
			{
				error = "invalid value for " + key;
				return false;
			}
		}
	}

	if (host.empty() || user.empty() || database.empty())
	{
		error = "host, user, or database is missing";
		return false;
	}
	return true;
}

static bool ParseQueriesFromFile(const string& path, vector<string>& queries)
{
	std::ifstream file(path.c_str());
	if (!file)
		return false;

	return SqlInput::ParseQueries(file, queries);
}


//native ORM:orm_create(table[], connectionHandle = 1);
AMX_DECLARE_NATIVE(Native::orm_create)
{
	const unsigned int connection_id = params[2];
	const char *table_name = NULL;
	amx_StrParam(amx, params[1], table_name);
	CLog::Get()->LogFunction(LOG_DEBUG, "orm_create", "table: \"%s\", connectionHandle: %d", table_name, connection_id);

	if(!CMySQLHandle::IsValid(connection_id))
		return ERROR_INVALID_CONNECTION_HANDLE("orm_create", connection_id);
	

	return static_cast<cell>(COrm::Create(table_name, CMySQLHandle::GetHandle(connection_id), amx));
}

//native orm_destroy(ORM:id);
AMX_DECLARE_NATIVE(Native::orm_destroy)
{
	const unsigned int orm_id = params[1];
	CLog::Get()->LogFunction(LOG_DEBUG, "orm_destroy", "orm_id: %d", orm_id);

	if(!COrm::IsValid(orm_id))
		return ERROR_INVALID_ORM_ID("orm_destroy", orm_id);


	COrm::GetOrm(orm_id)->Destroy();
	return 1;
}

//native ORM_Error:orm_errno(ORM:id);
AMX_DECLARE_NATIVE(Native::orm_errno)
{
	const unsigned int orm_id = params[1];
	CLog::Get()->LogFunction(LOG_DEBUG, "orm_errno", "orm_id: %d", orm_id);

	if(!COrm::IsValid(orm_id))
		return ERROR_INVALID_ORM_ID("orm_errno", orm_id);

	return static_cast<cell>(COrm::GetOrm(orm_id)->GetErrorID());
}

// native orm_apply_cache(ORM:id, row);
AMX_DECLARE_NATIVE(Native::orm_apply_cache)
{
	const unsigned int orm_id = params[1];
	const unsigned int row_idx = params[2];
	// result_idx was added later: scripts built with the old include pass two arguments.
	const cell result_idx = params[0] / sizeof(cell) >= 3 ? params[3] : 0;
	CLog::Get()->LogFunction(LOG_DEBUG, "orm_apply_cache", "orm_id: %d, row: %d, result: %d", orm_id, row_idx, result_idx);

	if(!COrm::IsValid(orm_id))
		return ERROR_INVALID_ORM_ID("orm_apply_cache", orm_id);

	if (result_idx < 0)
		return CLog::Get()->LogFunction(LOG_ERROR, "orm_apply_cache", "invalid result index ('%d')", result_idx);

	return COrm::GetOrm(orm_id)->ApplyActiveResult(row_idx, static_cast<size_t>(result_idx)) ? 1 : 0;
}

//native orm_select(ORM:id, callback[], format[], {Float, _}:...);
AMX_DECLARE_NATIVE(Native::orm_select)
{
	const int ConstParamCount = 3;
	const unsigned int orm_id = params[1];
	const char 
		*cb_format = NULL,
		*cb_name = NULL;
	amx_StrParam(amx, params[3], cb_format);
	amx_StrParam(amx, params[2], cb_name);
	CLog::Get()->LogFunction(LOG_DEBUG, "orm_select", "orm_id: %d, callback: \"%s\", format: \"%s\"", orm_id, cb_name, cb_format);

	if(!COrm::IsValid(orm_id))
		return ERROR_INVALID_ORM_ID("orm_select", orm_id);

	if (!CCallback::Get()->CheckCallbackFormat("orm_select", cb_format, amx, params, ConstParamCount))
		return 0;


	COrm *OrmObject = COrm::GetOrm(orm_id);
	CMySQLHandle *Handle = OrmObject->GetConnectionHandle();
	std::unique_ptr<CMySQLQuery> query(new CMySQLQuery);
	CCallback::Get()->BindOwner(query.get(), amx);

	if(OrmObject->GenerateSelectQuery(query->Query))
	{
		if (CLog::Get()->IsLogLevel(LOG_DEBUG))
		{
			string short_query(query->Query);
			if (MySQLOptions.Log_TruncateData)
				short_query.resize(64);
			CLog::Get()->LogFunction(LOG_DEBUG, "orm_select", "generated query: \"%s\"", short_query.c_str());
		}

		query->Callback.Name = (cb_name != NULL ? cb_name : string());
		if (cb_format != NULL)
			CCallback::Get()->FillCallbackParams(query->Callback.Params, cb_format, amx, params, ConstParamCount);

		query->Handle = Handle;
		query->Orm.Object = OrmObject;
		query->Orm.Lifetime = OrmObject->GetLifetime();
		query->Orm.Bound = true;
		query->Orm.Type = ORM_QUERYTYPE_SELECT;
	
		if (Handle->QueueQuery(std::move(query)))
			return 1;
		return 0;
	}
	else
	{
		return 0;
	}
}

//native orm_update(ORM:id);
AMX_DECLARE_NATIVE(Native::orm_update)
{
	const unsigned int orm_id = params[1];
	CLog::Get()->LogFunction(LOG_DEBUG, "orm_update", "orm_id: %d", orm_id);

	if(!COrm::IsValid(orm_id))
		return ERROR_INVALID_ORM_ID("orm_update", orm_id);
	

	COrm *OrmObject = COrm::GetOrm(orm_id);
	CMySQLHandle *Handle = OrmObject->GetConnectionHandle();
	std::unique_ptr<CMySQLQuery> query(new CMySQLQuery);
	CCallback::Get()->BindOwner(query.get(), amx);

	if(OrmObject->GenerateUpdateQuery(query->Query))
	{
		if (CLog::Get()->IsLogLevel(LOG_DEBUG))
		{
			string short_query(query->Query);
			if (MySQLOptions.Log_TruncateData)
				short_query.resize(64);
			CLog::Get()->LogFunction(LOG_DEBUG, "orm_update", "generated query: \"%s\"", short_query.c_str());
		}
		
		query->Handle = Handle;
		query->Orm.Object = OrmObject;
		query->Orm.Lifetime = OrmObject->GetLifetime();
		query->Orm.Bound = true;
		query->Orm.Type = ORM_QUERYTYPE_UPDATE;

		if (Handle->QueueQuery(std::move(query)))
			return 1;
		return 0;
	}
	else
	{
		return 0;
	}
}

//native orm_insert(ORM:id, callback[]="", format[]="", {Float, _}:...);
AMX_DECLARE_NATIVE(Native::orm_insert)
{
	static const int ConstParamCount = 3;
	const unsigned int orm_id = params[1];
	const char 
		*cb_format = NULL,
		*cb_name = NULL;
	amx_StrParam(amx, params[3], cb_format);
	amx_StrParam(amx, params[2], cb_name);
	CLog::Get()->LogFunction(LOG_DEBUG, "orm_insert", "orm_id: %d, callback: \"%s\", format: \"%s\"", orm_id, cb_name, cb_format);

	if(!COrm::IsValid(orm_id))
		return ERROR_INVALID_ORM_ID("orm_insert", orm_id);

	if (!CCallback::Get()->CheckCallbackFormat("orm_insert", cb_format, amx, params, ConstParamCount))
		return 0;


	COrm *OrmObject = COrm::GetOrm(orm_id);
	CMySQLHandle *Handle = OrmObject->GetConnectionHandle();
	std::unique_ptr<CMySQLQuery> query(new CMySQLQuery);
	CCallback::Get()->BindOwner(query.get(), amx);

	if(OrmObject->GenerateInsertQuery(query->Query))
	{
		if (CLog::Get()->IsLogLevel(LOG_DEBUG))
		{
			string short_query(query->Query);
			if (MySQLOptions.Log_TruncateData)
				short_query.resize(64);
			CLog::Get()->LogFunction(LOG_DEBUG, "orm_insert", "generated query: \"%s\"", short_query.c_str());
		}
		
		query->Callback.Name = (cb_name != NULL ? cb_name : string());
		if (cb_format != NULL)
			CCallback::Get()->FillCallbackParams(query->Callback.Params, cb_format, amx, params, ConstParamCount);
		
		query->Handle = Handle;
		query->Orm.Object = OrmObject;
		query->Orm.Lifetime = OrmObject->GetLifetime();
		query->Orm.Bound = true;
		query->Orm.Type = ORM_QUERYTYPE_INSERT;

		if (Handle->QueueQuery(std::move(query)))
			return 1;
		return 0;
	}
	else
	{
		return 0;
	}
}

//native orm_delete(ORM:id, bool:clearvars=true);
AMX_DECLARE_NATIVE(Native::orm_delete)
{
	const unsigned int orm_id = params[1];
	const bool clear_vars = (params[2] != 0);
	CLog::Get()->LogFunction(LOG_DEBUG, "orm_delete", "orm_id: %d, clearvars: %s", orm_id, clear_vars == true ? "true" : "false");

	if(!COrm::IsValid(orm_id))
		return ERROR_INVALID_ORM_ID("orm_delete", orm_id);


	COrm *OrmObject = COrm::GetOrm(orm_id);
	CMySQLHandle *Handle = OrmObject->GetConnectionHandle();
	std::unique_ptr<CMySQLQuery> query(new CMySQLQuery);
	CCallback::Get()->BindOwner(query.get(), amx);

	if(OrmObject->GenerateDeleteQuery(query->Query))
	{
		if (CLog::Get()->IsLogLevel(LOG_DEBUG))
		{
			string short_query(query->Query);
			if (MySQLOptions.Log_TruncateData)
				short_query.resize(64);
			CLog::Get()->LogFunction(LOG_DEBUG, "orm_delete", "generated query: \"%s\"", short_query.c_str());
		}
		
		query->Handle = Handle;
		query->Orm.Object = OrmObject;
		query->Orm.Lifetime = OrmObject->GetLifetime();
		query->Orm.Bound = true;
		query->Orm.Type = ORM_QUERYTYPE_DELETE;

		if (!Handle->QueueQuery(std::move(query)))
			return 0;

		if(clear_vars == true)
			OrmObject->ClearVariableValues();
	
		return 1;
	}
	else
	{
		return 0;
	}
}

//native orm_save(ORM:id, callback[]="", format[]="", {Float, _}:...);
AMX_DECLARE_NATIVE(Native::orm_save)
{
	static const int ConstParamCount = 3;
	const unsigned int orm_id = params[1];
	const char 
		*cb_format = NULL,
		*cb_name = NULL;
	amx_StrParam(amx, params[3], cb_format);
	amx_StrParam(amx, params[2], cb_name);
	CLog::Get()->LogFunction(LOG_DEBUG, "orm_save", "orm_id: %d, callback: \"%s\", format: \"%s\"", orm_id, cb_name, cb_format);

	if(!COrm::IsValid(orm_id))
		return ERROR_INVALID_ORM_ID("orm_save", orm_id);

	if (!CCallback::Get()->CheckCallbackFormat("orm_save", cb_format, amx, params, ConstParamCount))
		return 0;


	COrm *OrmObject = COrm::GetOrm(orm_id);
	CMySQLHandle *Handle = OrmObject->GetConnectionHandle();
	std::unique_ptr<CMySQLQuery> query(new CMySQLQuery);
	CCallback::Get()->BindOwner(query.get(), amx);


	query->Orm.Type = OrmObject->GenerateSaveQuery(query->Query);
	if(query->Orm.Type != ORM_QUERYTYPE_INVALID)
	{
		if (CLog::Get()->IsLogLevel(LOG_DEBUG))
		{
			string short_query(query->Query);
			if (MySQLOptions.Log_TruncateData)
				short_query.resize(64);
			CLog::Get()->LogFunction(LOG_DEBUG, "orm_save", "generated query: \"%s\"", short_query.c_str());
		}
		
		query->Callback.Name = (cb_name != NULL ? cb_name : string());
		if (cb_format != NULL)
			CCallback::Get()->FillCallbackParams(query->Callback.Params, cb_format, amx, params, ConstParamCount);
	
		query->Handle = Handle;
		query->Orm.Object = OrmObject;
		query->Orm.Lifetime = OrmObject->GetLifetime();
		query->Orm.Bound = true;

		if (Handle->QueueQuery(std::move(query)))
			return 1;
		return 0;
	}
	else
	{
		return 0;
	}
}

//native orm_addvar_int(ORM:id, &var, varname[]);
AMX_DECLARE_NATIVE(Native::orm_addvar_int)
{
	const char *var_name = NULL;
	cell *var_address = NULL;

	const unsigned int orm_id = params[1];
	amx_GetAddr(amx, params[2], &var_address);
	amx_StrParam(amx, params[3], var_name);
	CLog::Get()->LogFunction(LOG_DEBUG, "orm_addvar_int", "orm_id: %d, var: %p, varname: \"%s\"", orm_id, var_address, var_name);

	if (!COrm::IsValid(orm_id))
		return ERROR_INVALID_ORM_ID("orm_addvar_int", orm_id);


	return COrm::GetOrm(orm_id)->AddVariable(var_name, var_address, DATATYPE_INT) ? 1 : 0;
}

//native orm_addvar_float(ORM:id, &Float:var, varname[]);
AMX_DECLARE_NATIVE(Native::orm_addvar_float)
{
	const char *var_name = NULL;
	cell *var_address = NULL;

	const unsigned int orm_id = params[1];
	amx_GetAddr(amx, params[2], &var_address);
	amx_StrParam(amx, params[3], var_name);
	CLog::Get()->LogFunction(LOG_DEBUG, "orm_addvar_float", "orm_id: %d, var: %p, varname: \"%s\"", orm_id, var_address, var_name);

	if (!COrm::IsValid(orm_id))
		return ERROR_INVALID_ORM_ID("orm_addvar_float", orm_id);


	return COrm::GetOrm(orm_id)->AddVariable(var_name, var_address, DATATYPE_FLOAT) ? 1 : 0;
}

//native orm_addvar_string(ORM:id, var[], var_maxlen, varname[]);
AMX_DECLARE_NATIVE(Native::orm_addvar_string)
{
	const char *var_name = NULL;
	cell *var_address = NULL;

	const unsigned int orm_id = params[1];
	amx_GetAddr(amx, params[2], &var_address);
	const int var_maxlen = params[3];
	amx_StrParam(amx, params[4], var_name);
	CLog::Get()->LogFunction(LOG_DEBUG, "orm_addvar_string", "orm_id: %d, var: %p, var_maxlen: %d, varname: \"%s\"", orm_id, var_address, var_maxlen, var_name);

	if (!COrm::IsValid(orm_id))
		return ERROR_INVALID_ORM_ID("orm_addvar_string", orm_id);

	if (var_maxlen <= 0 || params[2] < 0 || amx->stp < 0 ||
	    static_cast<size_t>(params[2]) > static_cast<size_t>(amx->stp) ||
	    static_cast<size_t>(var_maxlen) >
	        (static_cast<size_t>(amx->stp) - static_cast<size_t>(params[2])) / sizeof(cell))
		return CLog::Get()->LogFunction(LOG_ERROR, "orm_addvar_string", "invalid variable length specified");


	return COrm::GetOrm(orm_id)->AddVariable(var_name, var_address, DATATYPE_STRING, static_cast<size_t>(var_maxlen)) ? 1 : 0;
}

//native orm_delvar(ORM:id, varname[]);
AMX_DECLARE_NATIVE(Native::orm_delvar)
{
	const unsigned int orm_id = params[1];
	const char *var_name = NULL;
	amx_StrParam(amx, params[2], var_name);
	CLog::Get()->LogFunction(LOG_DEBUG, "orm_delvar", "orm_id: %d, varname: \"%s\"", orm_id, var_name);

	if(!COrm::IsValid(orm_id))
		return ERROR_INVALID_ORM_ID("orm_delvar", orm_id);


	return COrm::GetOrm(orm_id)->RemoveVariable(var_name) ? 1 : 0;
}

// native orm_clear_vars(ORM:id);
AMX_DECLARE_NATIVE(Native::orm_clear_vars)
{
	const unsigned int orm_id = params[1];
	CLog::Get()->LogFunction(LOG_DEBUG, "orm_clear_vars", "orm_id: %d", orm_id);

	if (!COrm::IsValid(orm_id))
		return ERROR_INVALID_ORM_ID("orm_clear_vars", orm_id);

	COrm::GetOrm(orm_id)->ClearVariableValues();
	return 1;
}

//native orm_setkey(ORM:id, varname[]);
AMX_DECLARE_NATIVE(Native::orm_setkey)
{
	const unsigned int orm_id = params[1];
	const char *var_name = NULL;
	amx_StrParam(amx, params[2], var_name);
	CLog::Get()->LogFunction(LOG_DEBUG, "orm_setkey", "orm_id: %d, varname: \"%s\"", orm_id, var_name);

	if(!COrm::IsValid(orm_id))
		return ERROR_INVALID_ORM_ID("orm_setkey", orm_id);

	if(var_name == NULL)
		return CLog::Get()->LogFunction(LOG_ERROR, "orm_setkey", "empty variable name specified");
	

	return COrm::GetOrm(orm_id)->SetVariableAsKey(var_name) ? 1 : 0;
}


//native cache_affected_rows(connectionHandle = 1);
AMX_DECLARE_NATIVE(Native::cache_affected_rows)
{
	const unsigned int connection_id = params[1];
	CLog::Get()->LogFunction(LOG_DEBUG, "cache_affected_rows", "connection: %d", connection_id);

	if(CMySQLHandle::GetActiveHandle() == NULL)
		return CLog::Get()->LogFunction(LOG_WARNING, "cache_affected_rows", "no active cache");
	

	return static_cast<cell>(CMySQLHandle::GetActiveHandle()->GetActiveResult()->Selected()->AffectedRows());
}

//native cache_warning_count(connectionHandle = 1);
AMX_DECLARE_NATIVE(Native::cache_warning_count)
{
	const unsigned int connection_id = params[1];
	CLog::Get()->LogFunction(LOG_DEBUG, "cache_warning_count", "connection: %d", connection_id);

	if (CMySQLHandle::GetActiveHandle() == NULL)
		return CLog::Get()->LogFunction(LOG_WARNING, "cache_warning_count", "no active cache");
	

	return static_cast<cell>(CMySQLHandle::GetActiveHandle()->GetActiveResult()->Selected()->WarningCount());
}

//native cache_insert_id(connectionHandle = 1);
AMX_DECLARE_NATIVE(Native::cache_insert_id)
{
	const unsigned int connection_id = params[1];
	CLog::Get()->LogFunction(LOG_DEBUG, "cache_insert_id", "connection: %d", connection_id);

	if (CMySQLHandle::GetActiveHandle() == NULL)
		return CLog::Get()->LogFunction(LOG_WARNING, "cache_insert_id", "no active cache");
	

	return static_cast<cell>(CMySQLHandle::GetActiveHandle()->GetActiveResult()->Selected()->InsertID());
}


// native Cache:cache_save(connectionHandle = 1);
AMX_DECLARE_NATIVE(Native::cache_save)
{
	const unsigned int connection_id = params[1];
	CLog::Get()->LogFunction(LOG_DEBUG, "cache_save", "connection: %d", connection_id);

	if (CMySQLHandle::GetActiveHandle() == NULL)
		return CLog::Get()->LogFunction(LOG_WARNING, "cache_save", "no active cache");


	int cache_id = CMySQLHandle::GetActiveHandle()->SaveActiveResult();
	if(cache_id == 0)
		CLog::Get()->LogFunction(LOG_WARNING, "cache_save", "no active cache");

	return static_cast<cell>(cache_id);
}

// native cache_delete(Cache:id, connectionHandle = 1);
AMX_DECLARE_NATIVE(Native::cache_delete)
{
	const unsigned int connection_id = params[2];
	CLog::Get()->LogFunction(LOG_DEBUG, "cache_delete", "cache_id: %d, connection: %d", params[1], connection_id);

	if(!CMySQLHandle::IsValid(connection_id))
		return ERROR_INVALID_CONNECTION_HANDLE("cache_delete", connection_id);


	return static_cast<cell>(CMySQLHandle::GetHandle(connection_id)->DeleteSavedResult(params[1]));
}

// native cache_set_active(Cache:id, connectionHandle = 1);
AMX_DECLARE_NATIVE(Native::cache_set_active)
{
	const unsigned int connection_id = params[2];
	CLog::Get()->LogFunction(LOG_DEBUG, "cache_set_active", "cache_id: %d, connection: %d", params[1], connection_id);

	if(!CMySQLHandle::IsValid(connection_id))
		return ERROR_INVALID_CONNECTION_HANDLE("cache_set_active", connection_id);


	return static_cast<cell>(CMySQLHandle::GetHandle(connection_id)->SetActiveResult((int)params[1]) == true ? 1 : 0);
}

// native cache_is_valid(Cache:id, connectionHandle = 1);
AMX_DECLARE_NATIVE(Native::cache_is_valid)
{
	const unsigned int connection_id = params[2];
	CLog::Get()->LogFunction(LOG_DEBUG, "cache_is_valid", "cache_id: %d, connection: %d", params[1], connection_id);

	if (!CMySQLHandle::IsValid(connection_id))
		return ERROR_INVALID_CONNECTION_HANDLE("cache_is_valid", connection_id);


	return static_cast<cell>(CMySQLHandle::GetHandle(connection_id)->IsValidResult((int)params[1]) == true ? 1 : 0);
}

// native cache_get_row_count(connectionHandle = 1);
AMX_DECLARE_NATIVE(Native::cache_get_row_count)
{
	const unsigned int connection_id = params[1];
	CLog::Get()->LogFunction(LOG_DEBUG, "cache_get_row_count", "connection: %d", connection_id);

	if (CMySQLHandle::GetActiveHandle() == NULL)
		return CLog::Get()->LogFunction(LOG_WARNING, "cache_get_row_count", "no active cache");


	return static_cast<cell>(CMySQLHandle::GetActiveHandle()->GetActiveResult()->Selected()->GetRowCount());
}

// native cache_get_field_count(connectionHandle = 1);
AMX_DECLARE_NATIVE(Native::cache_get_field_count)
{
	const unsigned int connection_id = params[1];
	CLog::Get()->LogFunction(LOG_DEBUG, "cache_get_field_count", "connection: %d", connection_id);

	if (CMySQLHandle::GetActiveHandle() == NULL)
		return CLog::Get()->LogFunction(LOG_WARNING, "cache_get_field_count", "no active cache");


	return static_cast<cell>(CMySQLHandle::GetActiveHandle()->GetActiveResult()->Selected()->GetFieldCount());
}

// native cache_get_data(&num_rows, &num_fields, connectionHandle = 1);
AMX_DECLARE_NATIVE(Native::cache_get_data)
{
	const unsigned int connection_id = params[3];
	CLog::Get()->LogFunction(LOG_DEBUG, "cache_get_data", "connection: %d", connection_id);

	if (CMySQLHandle::GetActiveHandle() == NULL)
		return CLog::Get()->LogFunction(LOG_WARNING, "cache_get_data", "no active cache");


	const CMySQLResult *Result = CMySQLHandle::GetActiveHandle()->GetActiveResult()->Selected();

	cell *amx_address;
	amx_GetAddr(amx, params[1], &amx_address);
	(*amx_address) = static_cast<cell>(Result->GetRowCount());
	amx_GetAddr(amx, params[2], &amx_address);
	(*amx_address) = static_cast<cell>(Result->GetFieldCount());
	return 1;
}

// native cache_get_field_name(field_index, dest[], connectionHandle = 1, max_len = sizeof(destination))
AMX_DECLARE_NATIVE(Native::cache_get_field_name)
{
	const unsigned int connection_id = params[3];
	const unsigned int
		field_idx = params[1],
		max_len = params[4];
	CLog::Get()->LogFunction(LOG_DEBUG, "cache_get_field_name", "field_index: %d, connection: %d, max_len: %d", field_idx, connection_id, max_len);

	if (CMySQLHandle::GetActiveHandle() == NULL)
		return CLog::Get()->LogFunction(LOG_WARNING, "cache_get_field_name", "no active cache");

	
	const char *field_name = CMySQLHandle::GetActiveHandle()->GetActiveResult()->Selected()->GetFieldName(field_idx);
	amx_SetCString(amx, params[2], field_name == NULL ? "NULL" : field_name, params[4]);
	return 1;
}

// native cache_get_row(row, field_idx, destination[], connectionHandle = 1, max_len=sizeof(destination));
AMX_DECLARE_NATIVE(Native::cache_get_row)
{
	const unsigned int connection_id = params[4];
	const unsigned int 
		row_idx = params[1],
		field_idx = params[2],
		max_len = params[5];
	CLog::Get()->LogFunction(LOG_DEBUG, "cache_get_row", "row: %d, field_idx: %d, connection: %d, max_len: %d", row_idx, field_idx, connection_id, max_len);

	if (CMySQLHandle::GetActiveHandle() == NULL)
		return CLog::Get()->LogFunction(LOG_WARNING, "cache_get_row", "no active cache");

	
	const char *row_data = CMySQLHandle::GetActiveHandle()->GetActiveResult()->Selected()->GetRowData(row_idx, field_idx);
	amx_SetCString(amx, params[3], row_data == NULL ? "NULL" : row_data, max_len);
	return 1;
}

// native cache_get_row_int(row, field_idx, connectionHandle = 1);
AMX_DECLARE_NATIVE(Native::cache_get_row_int)
{
	const unsigned int connection_id = params[3];
	const unsigned int
		row_idx = params[1],
		field_idx = params[2];
	CLog::Get()->LogFunction(LOG_DEBUG, "cache_get_row_int", "row: %d, field_idx: %d, connection: %d", row_idx, field_idx, connection_id);
	
	if (CMySQLHandle::GetActiveHandle() == NULL)
		return CLog::Get()->LogFunction(LOG_WARNING, "cache_get_row_int", "no active cache");

	
	int return_val = 0;
	if (ConvertStrToInt(CMySQLHandle::GetActiveHandle()->GetActiveResult()->Selected()->GetRowData(row_idx, field_idx), return_val) == false)
	{
		CLog::Get()->LogFunction(LOG_ERROR, "cache_get_row_int", "invalid datatype");
		return_val = 0;
	}

	return static_cast<cell>(return_val);
}

// native Float:cache_get_row_float(row, field_idx, connectionHandle = 1);
AMX_DECLARE_NATIVE(Native::cache_get_row_float)
{
	const unsigned int connection_id = params[3];
	const unsigned int
		row_idx = params[1],
		field_idx = params[2];
	CLog::Get()->LogFunction(LOG_DEBUG, "cache_get_row_float", "row: %d, field_idx: %d, connection: %d", row_idx, field_idx, connection_id);
	
	if (CMySQLHandle::GetActiveHandle() == NULL)
		return CLog::Get()->LogFunction(LOG_WARNING, "cache_get_row_float", "no active cache");

	
	float return_val = 0.0f;
	if (ConvertStrToFloat(CMySQLHandle::GetActiveHandle()->GetActiveResult()->Selected()->GetRowData(row_idx, field_idx), return_val) == false)
	{
		CLog::Get()->LogFunction(LOG_ERROR, "cache_get_row_float", "invalid datatype");
		return_val = 0.0f;
	}
	
	return amx_ftoc(return_val);
}

// native bool:cache_get_row_bool(row, field_idx, connectionHandle = 1);
// true for any non-zero number (MySQL BOOL/TINYINT(1) columns hold 0 or 1).
AMX_DECLARE_NATIVE(Native::cache_get_row_bool)
{
	const unsigned int connection_id = params[3];
	const unsigned int
		row_idx = params[1],
		field_idx = params[2];
	CLog::Get()->LogFunction(LOG_DEBUG, "cache_get_row_bool", "row: %d, field_idx: %d, connection: %d", row_idx, field_idx, connection_id);

	if (CMySQLHandle::GetActiveHandle() == NULL)
		return CLog::Get()->LogFunction(LOG_WARNING, "cache_get_row_bool", "no active cache");


	int value = 0;
	if (ConvertStrToInt(CMySQLHandle::GetActiveHandle()->GetActiveResult()->Selected()->GetRowData(row_idx, field_idx), value) == false)
	{
		CLog::Get()->LogFunction(LOG_ERROR, "cache_get_row_bool", "invalid datatype");
		return 0;
	}

	return value != 0 ? 1 : 0;
}

// native cache_get_field_content(row, const field_name[], destination[], connectionHandle = 1, max_len=sizeof(destination));
AMX_DECLARE_NATIVE(Native::cache_get_field_content)
{
	const unsigned int connection_id = params[4];
	const unsigned int 
		row_idx = params[1],
		max_len = params[5];
	const char *field_name = NULL;
	amx_StrParam(amx, params[2], field_name);
	CLog::Get()->LogFunction(LOG_DEBUG, "cache_get_field_content", "row: %d, field_name: \"%s\", connection: %d, max_len: %d", row_idx, field_name, connection_id, max_len);

	if (CMySQLHandle::GetActiveHandle() == NULL)
		return CLog::Get()->LogFunction(LOG_WARNING, "cache_get_field_content", "no active cache");


	const char *field_data = CMySQLHandle::GetActiveHandle()->GetActiveResult()->Selected()->GetRowDataByName(row_idx, field_name);
	amx_SetCString(amx, params[3], field_data == NULL ? "NULL" : field_data, max_len);
	return 1;
}

// native cache_get_field_content_int(row, const field_name[], connectionHandle = 1);
AMX_DECLARE_NATIVE(Native::cache_get_field_content_int)
{
	const unsigned int connection_id = params[3];
	const unsigned int row_idx = params[1];
	const char *field_name = NULL;
	amx_StrParam(amx, params[2], field_name);
	CLog::Get()->LogFunction(LOG_DEBUG, "cache_get_field_content_int", "row: %d, field_name: \"%s\", connection: %d", row_idx, field_name, connection_id);

	if (CMySQLHandle::GetActiveHandle() == NULL)
		return CLog::Get()->LogFunction(LOG_WARNING, "cache_get_field_content_int", "no active cache");


	int return_val = 0;
	if (ConvertStrToInt(CMySQLHandle::GetActiveHandle()->GetActiveResult()->Selected()->GetRowDataByName(row_idx, field_name), return_val) == false)
	{
		CLog::Get()->LogFunction(LOG_ERROR, "cache_get_field_content_int", "invalid datatype");
		return_val = 0;
	}

	return static_cast<cell>(return_val);
}

// native Float:cache_get_field_content_float(row, const field_name[], connectionHandle = 1);
AMX_DECLARE_NATIVE(Native::cache_get_field_content_float)
{
	const unsigned int connection_id = params[3];
	const unsigned int row_idx = params[1];
	const char *field_name = NULL;
	amx_StrParam(amx, params[2], field_name);
	CLog::Get()->LogFunction(LOG_DEBUG, "cache_get_field_content_float", "row: %d, field_name: \"%s\", connection: %d", row_idx, field_name, connection_id);

	if (CMySQLHandle::GetActiveHandle() == NULL)
		return CLog::Get()->LogFunction(LOG_WARNING, "cache_get_field_content_float", "no active cache");


	float return_val = 0.0f;
	if (ConvertStrToFloat(CMySQLHandle::GetActiveHandle()->GetActiveResult()->Selected()->GetRowDataByName(row_idx, field_name), return_val) == false)
	{
		CLog::Get()->LogFunction(LOG_ERROR, "cache_get_field_content_float", "invalid datatype");
		return_val = 0.0f;
	}

	return amx_ftoc(return_val);
}

// native bool:cache_get_field_content_bool(row, const field_name[], connectionHandle = 1);
// true for any non-zero number (MySQL BOOL/TINYINT(1) columns hold 0 or 1).
AMX_DECLARE_NATIVE(Native::cache_get_field_content_bool)
{
	const unsigned int connection_id = params[3];
	const unsigned int row_idx = params[1];
	const char *field_name = NULL;
	amx_StrParam(amx, params[2], field_name);
	CLog::Get()->LogFunction(LOG_DEBUG, "cache_get_field_content_bool", "row: %d, field_name: \"%s\", connection: %d", row_idx, field_name, connection_id);

	if (CMySQLHandle::GetActiveHandle() == NULL)
		return CLog::Get()->LogFunction(LOG_WARNING, "cache_get_field_content_bool", "no active cache");


	int value = 0;
	if (ConvertStrToInt(CMySQLHandle::GetActiveHandle()->GetActiveResult()->Selected()->GetRowDataByName(row_idx, field_name), value) == false)
	{
		CLog::Get()->LogFunction(LOG_ERROR, "cache_get_field_content_bool", "invalid datatype");
		return 0;
	}

	return value != 0 ? 1 : 0;
}

// native cache_get_query_exec_time(E_EXECTIME_UNIT:unit = UNIT_MICROSECONDS);
AMX_DECLARE_NATIVE(Native::cache_get_query_exec_time)
{
	const int time_unit = params[1];
	CLog::Get()->LogFunction(LOG_DEBUG, "cache_get_query_exec_time", "unit: %d", time_unit);

	if (CMySQLHandle::GetActiveHandle() == NULL)
		return CLog::Get()->LogFunction(LOG_WARNING, "cache_get_query_exec_time", "no active cache");

	if(time_unit != UNIT_MILLISECONDS && time_unit != UNIT_MICROSECONDS)
		return CLog::Get()->LogFunction(LOG_ERROR, "cache_get_query_exec_time", "invalid unit");


	return static_cast<cell>(CMySQLHandle::GetActiveHandle()->GetActiveResult()->Selected()->GetQueryExecutionTime(time_unit));
}

// native cache_get_query_string(destination[], max_len = sizeof(destination));
AMX_DECLARE_NATIVE(Native::cache_get_query_string)
{
	const int max_len = static_cast<int>(params[2]);
	CLog::Get()->LogFunction(LOG_DEBUG, "cache_get_query_string", "max_len: %d", max_len);

	if (CMySQLHandle::GetActiveHandle() == NULL)
		return CLog::Get()->LogFunction(LOG_WARNING, "cache_get_query_string", "no active cache");


	amx_SetCString(amx, params[1], CMySQLHandle::GetActiveHandle()->GetActiveResult()->Selected()->GetQueryString().c_str(), max_len);
	return 1;
}

// ---------------------------------------------------------------------------
// R41-style cache getters. They return 1 on success and 0 on failure (no
// active cache, invalid row/field, unknown column or a value that is not a
// number), so a real 0 can be told apart from an error. SQL NULL is reported
// by cache_is_value_*_null; the string getters write "NULL" for it, and the
// int/float getters fail and leave the destination untouched.
// ---------------------------------------------------------------------------

static const CMySQLResult *GetActiveResultFor(const char *native)
{
	CMySQLHandle *handle = CMySQLHandle::GetActiveHandle();
	if (handle == NULL || handle->GetActiveResult() == NULL)
	{
		CLog::Get()->LogFunction(LOG_WARNING, native, "no active cache");
		return NULL;
	}
	return handle->GetActiveResult()->Selected();
}

// Reads the value at params[1] (row) and params[2] (field index, or column
// name when by_name is set).
static bool GetCacheValue(AMX *amx, cell *params, bool by_name, const char *native, const char *&data)
{
	const CMySQLResult *result = GetActiveResultFor(native);
	if (result == NULL)
		return false;

	const unsigned int row_idx = static_cast<unsigned int>(params[1]);
	if (by_name)
	{
		const char *field_name = NULL;
		amx_StrParam(amx, params[2], field_name);
		if (!result->GetValueByName(row_idx, field_name, data))
		{
			CLog::Get()->LogFunction(LOG_WARNING, native, "invalid row ('%d') or field name (\"%s\") (Query: \"%s\")",
				params[1], field_name != NULL ? field_name : "", result->GetQueryString().c_str());
			return false;
		}
	}
	else if (!result->GetValue(row_idx, static_cast<unsigned int>(params[2]), data))
	{
		CLog::Get()->LogFunction(LOG_WARNING, native, "invalid row ('%d') or field index ('%d') (Query: \"%s\")",
			params[1], params[2], result->GetQueryString().c_str());
		return false;
	}

	if (CLog::Get()->IsLogLevel(LOG_DEBUG))
	{
		string shown(data != NULL ? data : "NULL");
		if (MySQLOptions.Log_TruncateData && shown.length() > 1024)
			shown.resize(1024);
		CLog::Get()->LogFunction(LOG_DEBUG, native, "row: %d, data: \"%s\"", params[1], shown.c_str());
	}
	return true;
}

static cell GetCacheString(AMX *amx, cell *params, bool by_name, const char *native)
{
	const char *data = NULL;
	if (!GetCacheValue(amx, params, by_name, native, data))
		return 0;
	amx_SetCString(amx, params[3], data != NULL ? data : "NULL", params[4]);
	return 1;
}

static cell GetCacheInt(AMX *amx, cell *params, bool by_name, const char *native)
{
	const char *data = NULL;
	if (!GetCacheValue(amx, params, by_name, native, data))
		return 0;
	int value = 0;
	if (!ConvertStrToInt(data, value))
	{
		CLog::Get()->LogFunction(LOG_WARNING, native, "value \"%s\" is not an integer", data != NULL ? data : "NULL");
		return 0;
	}
	cell *dest = NULL;
	if (amx_GetAddr(amx, params[3], &dest) != AMX_ERR_NONE || dest == NULL)
		return 0;
	*dest = static_cast<cell>(value);
	return 1;
}

static cell GetCacheFloat(AMX *amx, cell *params, bool by_name, const char *native)
{
	const char *data = NULL;
	if (!GetCacheValue(amx, params, by_name, native, data))
		return 0;
	float value = 0.0f;
	if (!ConvertStrToFloat(data, value))
	{
		CLog::Get()->LogFunction(LOG_WARNING, native, "value \"%s\" is not a number", data != NULL ? data : "NULL");
		return 0;
	}
	cell *dest = NULL;
	if (amx_GetAddr(amx, params[3], &dest) != AMX_ERR_NONE || dest == NULL)
		return 0;
	*dest = amx_ftoc(value);
	return 1;
}

static cell GetCacheIsNull(AMX *amx, cell *params, bool by_name, const char *native)
{
	const char *data = NULL;
	if (!GetCacheValue(amx, params, by_name, native, data))
		return 0;
	cell *dest = NULL;
	if (amx_GetAddr(amx, params[3], &dest) != AMX_ERR_NONE || dest == NULL)
		return 0;
	*dest = data == NULL ? 1 : 0;
	return 1;
}

// native cache_get_value_index(row_idx, column_idx, destination[], max_len = sizeof(destination));
AMX_DECLARE_NATIVE(Native::cache_get_value_index)
{
	return GetCacheString(amx, params, false, "cache_get_value_index");
}

// native cache_get_value_index_int(row_idx, column_idx, &destination);
AMX_DECLARE_NATIVE(Native::cache_get_value_index_int)
{
	return GetCacheInt(amx, params, false, "cache_get_value_index_int");
}

// native cache_get_value_index_float(row_idx, column_idx, &Float:destination);
AMX_DECLARE_NATIVE(Native::cache_get_value_index_float)
{
	return GetCacheFloat(amx, params, false, "cache_get_value_index_float");
}

// native cache_is_value_index_null(row_idx, column_idx, &bool:destination);
AMX_DECLARE_NATIVE(Native::cache_is_value_index_null)
{
	return GetCacheIsNull(amx, params, false, "cache_is_value_index_null");
}

// native cache_get_value_name(row_idx, const column_name[], destination[], max_len = sizeof(destination));
AMX_DECLARE_NATIVE(Native::cache_get_value_name)
{
	return GetCacheString(amx, params, true, "cache_get_value_name");
}

// native cache_get_value_name_int(row_idx, const column_name[], &destination);
AMX_DECLARE_NATIVE(Native::cache_get_value_name_int)
{
	return GetCacheInt(amx, params, true, "cache_get_value_name_int");
}

// native cache_get_value_name_float(row_idx, const column_name[], &Float:destination);
AMX_DECLARE_NATIVE(Native::cache_get_value_name_float)
{
	return GetCacheFloat(amx, params, true, "cache_get_value_name_float");
}

// native cache_is_value_name_null(row_idx, const column_name[], &bool:destination);
AMX_DECLARE_NATIVE(Native::cache_is_value_name_null)
{
	return GetCacheIsNull(amx, params, true, "cache_is_value_name_null");
}

// native E_MYSQL_FIELD_TYPE:cache_get_field_type(field_index);
AMX_DECLARE_NATIVE(Native::cache_get_field_type)
{
	const CMySQLResult *result = GetActiveResultFor("cache_get_field_type");
	if (result == NULL)
		return -1;

	enum_field_types type;
	if (!result->GetFieldType(static_cast<unsigned int>(params[1]), type))
	{
		CLog::Get()->LogFunction(LOG_WARNING, "cache_get_field_type", "invalid field index ('%d')", params[1]);
		return -1;
	}
	return static_cast<cell>(type);
}

// native cache_get_result_count(&destination);
AMX_DECLARE_NATIVE(Native::cache_get_result_count)
{
	CMySQLHandle *handle = CMySQLHandle::GetActiveHandle();
	if (handle == NULL || handle->GetActiveResult() == NULL)
		return CLog::Get()->LogFunction(LOG_WARNING, "cache_get_result_count", "no active cache");

	cell *dest = NULL;
	if (amx_GetAddr(amx, params[1], &dest) != AMX_ERR_NONE || dest == NULL)
		return 0;
	*dest = static_cast<cell>(handle->GetActiveResult()->GetResultCount());
	return 1;
}

// native cache_set_result(result_index);
AMX_DECLARE_NATIVE(Native::cache_set_result)
{
	CLog::Get()->LogFunction(LOG_DEBUG, "cache_set_result", "result_index: %d", params[1]);
	CMySQLHandle *handle = CMySQLHandle::GetActiveHandle();
	if (handle == NULL || handle->GetActiveResult() == NULL)
		return CLog::Get()->LogFunction(LOG_WARNING, "cache_set_result", "no active cache");

	if (params[1] < 0 || !handle->GetActiveResult()->SelectResult(static_cast<size_t>(params[1])))
		return CLog::Get()->LogFunction(LOG_WARNING, "cache_set_result", "invalid result index ('%d'), the cache has %d result(s)",
			params[1], static_cast<int>(handle->GetActiveResult()->GetResultCount()));
	return 1;
}

// native cache_unset_active();
AMX_DECLARE_NATIVE(Native::cache_unset_active)
{
	CLog::Get()->LogFunction(LOG_DEBUG, "cache_unset_active", "");
	CMySQLHandle::UnsetActiveHandle();
	return 1;
}

// native bool:cache_is_any_active();
AMX_DECLARE_NATIVE(Native::cache_is_any_active)
{
	CMySQLHandle *handle = CMySQLHandle::GetActiveHandle();
	return (handle != NULL && handle->GetActiveResult() != NULL) ? 1 : 0;
}

//native mysql_connect(const host[], const user[], const database[], const password[], port = 3306, bool:autoreconnect = true, pool_size = 2);
AMX_DECLARE_NATIVE(Native::mysql_connect)
{
	const char
		*host = NULL, 
		*user = NULL, 
		*db = NULL, 
		*pass = NULL;

	amx_StrParam(amx, params[1], host);
	amx_StrParam(amx, params[2], user);
	amx_StrParam(amx, params[3], db);
	amx_StrParam(amx, params[4], pass);

	const size_t port = params[5];
	const bool auto_reconnect = !!(params[6]);
	const size_t pool_size = params[7];

	CLog::Get()->LogFunction(LOG_DEBUG, "mysql_connect", "host: \"%s\", user: \"%s\", database: \"%s\", password: \"****\", port: %d, autoreconnect: %s, pool_size: %d", host, user, db, port, auto_reconnect == true ? "true" : "false", pool_size);

	if(host == NULL || user == NULL || db == NULL)
		return CLog::Get()->LogFunction(LOG_ERROR, "mysql_connect", "empty connection data specified");
	

	CMySQLTLSOptions options;
	options.MultiStatements = MySQLOptions.MultiStatements;
	CMySQLHandle *Handle = CMySQLHandle::Create(host, user, pass != NULL ? pass : "", db, port, pool_size, auto_reconnect, options);
	if (Handle == NULL) return 0;
	Handle->ExecuteOnConnections([](CMySQLConnection *connection) { connection->Connect(); });

	return static_cast<cell>(Handle->GetID());
}

//native mysql_connect_ssl(const host[], const user[], const database[], const password[], const key_file[] = "", const cert_file[] = "", const ca_file[] = "", const ca_path[] = "", const cipher[] = "", port = 3306, bool:autoreconnect = true, pool_size = 2);
AMX_DECLARE_NATIVE(Native::mysql_connect_ssl)
{
	const char *host = NULL, *user = NULL, *database = NULL, *password = NULL;
	const char *keyFile = NULL, *certFile = NULL, *caFile = NULL, *caPath = NULL, *cipher = NULL;
	amx_StrParam(amx, params[1], host);
	amx_StrParam(amx, params[2], user);
	amx_StrParam(amx, params[3], database);
	amx_StrParam(amx, params[4], password);
	amx_StrParam(amx, params[5], keyFile);
	amx_StrParam(amx, params[6], certFile);
	amx_StrParam(amx, params[7], caFile);
	amx_StrParam(amx, params[8], caPath);
	amx_StrParam(amx, params[9], cipher);

	if (host == NULL || user == NULL || database == NULL)
		return CLog::Get()->LogFunction(LOG_ERROR, "mysql_connect_ssl", "empty connection data specified");

	CMySQLTLSOptions tls;
	tls.Enabled = true;
	tls.KeyFile = keyFile != NULL ? keyFile : "";
	tls.CertFile = certFile != NULL ? certFile : "";
	tls.CAFile = caFile != NULL ? caFile : "";
	tls.CAPath = caPath != NULL ? caPath : "";
	tls.Cipher = cipher != NULL ? cipher : "";
	tls.MultiStatements = MySQLOptions.MultiStatements;

	const size_t port = params[10];
	const bool autoReconnect = params[11] != 0;
	const size_t poolSize = params[12];
	CMySQLHandle *handle = CMySQLHandle::Create(host, user, password != NULL ? password : "", database, port, poolSize, autoReconnect, tls);
	if (handle == NULL) return 0;
	handle->ExecuteOnConnections([](CMySQLConnection *connection) { connection->Connect(); });
	return static_cast<cell>(handle->GetID());
}

//native mysql_connect_file(const file_name[] = "mysql.ini");
AMX_DECLARE_NATIVE(Native::mysql_connect_file)
{
	const char *fileName = NULL;
	amx_StrParam(amx, params[1], fileName);
	const string name = fileName != NULL ? fileName : "mysql.ini";
	if (name.empty() || name.find("..") != string::npos || name.find_first_of("/\\") != string::npos)
		return CLog::Get()->LogFunction(LOG_ERROR, "mysql_connect_file", "connection file must be in the server root");

	string host, user, database, password, error;
	size_t port = 3306;
	size_t poolSize = 2;
	bool autoReconnect = true;
	CMySQLTLSOptions tls;
	tls.MultiStatements = MySQLOptions.MultiStatements;
	if (!LoadConnectionFile(name, host, user, database, password, port, autoReconnect, poolSize, tls, error))
		return CLog::Get()->LogFunction(LOG_ERROR, "mysql_connect_file", "%s (%s)", error.c_str(), name.c_str());

	CMySQLHandle *handle = CMySQLHandle::Create(host, user, password, database, port, poolSize, autoReconnect, tls);
	if (handle == NULL) return 0;
	handle->ExecuteOnConnections([](CMySQLConnection *connection) { connection->Connect(); });
	return static_cast<cell>(handle->GetID());
}

//native mysql_close(connectionHandle = 1);
AMX_DECLARE_NATIVE(Native::mysql_close)
{
	const unsigned int connection_id = params[1];
	CLog::Get()->LogFunction(LOG_DEBUG, "mysql_close", "connection: %d", connection_id);

	if(!CMySQLHandle::IsValid(connection_id))
		return ERROR_INVALID_CONNECTION_HANDLE("mysql_close", connection_id);
	

	CMySQLHandle *Handle = CMySQLHandle::GetHandle(connection_id);
	
	ClearPreparedStatements(connection_id);
	ClearTransactions(connection_id);
	Handle->Destroy();

	CCallback::Get()->ClearByHandle(Handle);
	return 1;
}

//native mysql_reconnect(connectionHandle = 1);
AMX_DECLARE_NATIVE(Native::mysql_reconnect)
{
	const unsigned int connection_id = params[1];
	CLog::Get()->LogFunction(LOG_DEBUG, "mysql_reconnect", "connection: %d", connection_id);

	if(!CMySQLHandle::IsValid(connection_id))
		return ERROR_INVALID_CONNECTION_HANDLE("mysql_reconnect", connection_id);
	

	CMySQLHandle *Handle = CMySQLHandle::GetHandle(connection_id);

	Handle->ExecuteOnConnections([](CMySQLConnection *connection) { connection->Reconnect(); });
	return 1;
}

//native mysql_option(E_MYSQL_OPTION:type, value);
AMX_DECLARE_NATIVE(Native::mysql_option)
{
	const unsigned short option_type = params[1];
	const int option_value = params[2];
	CLog::Get()->LogFunction(LOG_DEBUG, "mysql_option", "option: %d, value: %d", option_type, option_value);


	switch(option_type)
	{
		case DUPLICATE_CONNECTIONS:
			MySQLOptions.DuplicateConnections = (option_value != 0);
			break;
		case LOG_TRUNCATE_DATA:
			MySQLOptions.Log_TruncateData = (option_value != 0);
			break;
		case MULTI_STATEMENTS:
			MySQLOptions.MultiStatements = (option_value != 0);
			break;
		default:
			return CLog::Get()->LogFunction(LOG_ERROR, "mysql_option", "invalid option");
	}

	return 1;
}

//native mysql_current_handle();
AMX_DECLARE_NATIVE(Native::mysql_current_handle)
{
	CLog::Get()->LogFunction(LOG_DEBUG, "mysql_current_handle", "");


	int connection_id = 0;
	if(CMySQLHandle::GetActiveHandle() != NULL)
		connection_id = CMySQLHandle::GetActiveHandle()->GetID();

	return static_cast<cell>(connection_id);
}

//native mysql_unprocessed_queries(connectionHandle = 1);
AMX_DECLARE_NATIVE(Native::mysql_unprocessed_queries)
{
	const unsigned int connection_id = params[1];
	CLog::Get()->LogFunction(LOG_DEBUG, "mysql_unprocessed_queries", "connection: %d", connection_id);

	if(!CMySQLHandle::IsValid(connection_id))
		return ERROR_INVALID_CONNECTION_HANDLE("mysql_unprocessed_queries", connection_id);


	return static_cast<cell>(CMySQLHandle::GetHandle(connection_id)->GetUnprocessedQueryCount());
}


//native mysql_pquery(conhandle, query[], callback[], format[], {Float,_}:...);
AMX_DECLARE_NATIVE(Native::mysql_pquery)
{
	static const int ConstParamCount = 4;
	const unsigned int connection_id = params[1];

	const char
		*query_str = NULL,
		*cb_name = NULL,
		*cb_format = NULL;
	amx_StrParam(amx, params[2], query_str);
	amx_StrParam(amx, params[3], cb_name);
	amx_StrParam(amx, params[4], cb_format);

	if (CLog::Get()->IsLogLevel(LOG_DEBUG))
	{
		string short_query(query_str == NULL ? "" : query_str);
		if (MySQLOptions.Log_TruncateData)
			short_query.resize(64);
		CLog::Get()->LogFunction(LOG_DEBUG, "mysql_pquery", "connection: %d, query: \"%s\", callback: \"%s\", format: \"%s\"", connection_id, short_query.c_str(), cb_name, cb_format);
	}

	if (!CMySQLHandle::IsValid(connection_id))
		return ERROR_INVALID_CONNECTION_HANDLE("mysql_pquery", connection_id);

	if (!CCallback::Get()->CheckCallbackFormat("mysql_pquery", cb_format, amx, params, ConstParamCount))
		return 0;


	CMySQLHandle *Handle = CMySQLHandle::GetHandle(connection_id);
	std::unique_ptr<CMySQLQuery> query(new CMySQLQuery);
	CCallback::Get()->BindOwner(query.get(), amx);

	query->Query = (query_str != NULL ? query_str : string());
	query->Callback.Name = (cb_name != NULL ? cb_name : string());
	if (cb_format != NULL)
		CCallback::Get()->FillCallbackParams(query->Callback.Params, cb_format, amx, params, ConstParamCount);

	query->Handle = Handle;
	
	if (Handle->QueueQuery(std::move(query), true))
		return 1;
	return 0;
}

//native mysql_tquery(conhandle, query[], callback[], format[], {Float,_}:...);
AMX_DECLARE_NATIVE(Native::mysql_tquery)
{
	static const int ConstParamCount = 4;
	const unsigned int connection_id = params[1];

	const char 
		*query_str = NULL,
		*cb_name = NULL,
		*cb_format = NULL;
	amx_StrParam(amx, params[2], query_str);
	amx_StrParam(amx, params[3], cb_name);
	amx_StrParam(amx, params[4], cb_format);

	if(CLog::Get()->IsLogLevel(LOG_DEBUG))
	{
		string short_query(query_str == NULL ? "" : query_str);
		if (MySQLOptions.Log_TruncateData)
			short_query.resize(64);
		CLog::Get()->LogFunction(LOG_DEBUG, "mysql_tquery", "connection: %d, query: \"%s\", callback: \"%s\", format: \"%s\"", connection_id, short_query.c_str(), cb_name, cb_format);
	}

	if(!CMySQLHandle::IsValid(connection_id))
		return ERROR_INVALID_CONNECTION_HANDLE("mysql_tquery", connection_id);

	if (!CCallback::Get()->CheckCallbackFormat("mysql_tquery", cb_format, amx, params, ConstParamCount))
		return 0;


	CMySQLHandle *Handle = CMySQLHandle::GetHandle(connection_id);
	std::unique_ptr<CMySQLQuery> query(new CMySQLQuery);
	CCallback::Get()->BindOwner(query.get(), amx);

	query->Query = (query_str != NULL ? query_str : string());
	query->Callback.Name = (cb_name != NULL ? cb_name : string());
	if (cb_format != NULL)
		CCallback::Get()->FillCallbackParams(query->Callback.Params, cb_format, amx, params, ConstParamCount);

	query->Handle = Handle;
	
	if (Handle->QueueQuery(std::move(query)))
		return 1;
	return 0;
}


//native Cache:mysql_query(conhandle, query[], bool:use_cache = true);
AMX_DECLARE_NATIVE(Native::mysql_query)
{
	const unsigned int connection_id = params[1];
	const char *query_str = NULL;
	amx_StrParam(amx, params[2], query_str);
	const bool use_cache = (params[3] != 0);

	if(CLog::Get()->IsLogLevel(LOG_DEBUG))
	{
		string short_query(query_str == NULL ? "" : query_str);
		if (MySQLOptions.Log_TruncateData)
			short_query.resize(64);
		CLog::Get()->LogFunction(LOG_DEBUG, "mysql_query", "connection: %d, query: \"%s\", use_cache: %s", connection_id, short_query.c_str(), use_cache == true ? "true" : "false");
	}

	if(!CMySQLHandle::IsValid(connection_id))
		return ERROR_INVALID_CONNECTION_HANDLE("mysql_query", connection_id);


	int stored_result_id = 0;
	CMySQLHandle *Handle = CMySQLHandle::GetHandle(connection_id);
	CMySQLQuery query;
	query.Query = (query_str != NULL ? query_str : string());
	query.Handle = Handle;
	query.Unthreaded = true;

	query.Execute(Handle->GetMainConnection()->GetMysqlPtr());

	if(use_cache == true)
	{
		//first we set this result as active
		Handle->SetActiveResult(query.Result);
		//now we can save the result
		stored_result_id = Handle->SaveActiveResult();
		query.Result = NULL;
	}
	return static_cast<cell>(stored_result_id);
}

//native MySQLStatement:mysql_stmt_prepare(connectionHandle, const query[]);
AMX_DECLARE_NATIVE(Native::mysql_stmt_prepare)
{
	const unsigned int connectionID = params[1];
	const char *queryText = NULL;
	amx_StrParam(amx, params[2], queryText);
	if (!CMySQLHandle::IsValid(connectionID))
		return ERROR_INVALID_CONNECTION_HANDLE("mysql_stmt_prepare", connectionID);
	if (queryText == NULL || *queryText == '\0')
		return CLog::Get()->LogFunction(LOG_ERROR, "mysql_stmt_prepare", "query must not be empty");

	const unsigned int statementID = GetNextFreeId(PreparedStatements, NextPreparedStatementID);
	CPreparedStatementTemplate statement;
	statement.ConnectionID = connectionID;
	statement.Query = queryText;
	PreparedStatements.insert(std::make_pair(statementID, statement));
	return static_cast<cell>(statementID);
}

static CPreparedStatementTemplate *GetPreparedStatement(unsigned int statementID, const char *function)
{
	std::map<unsigned int, CPreparedStatementTemplate>::iterator it = PreparedStatements.find(statementID);
	if (it == PreparedStatements.end())
	{
		CLog::Get()->LogFunction(LOG_ERROR, function, "invalid prepared statement handle (id: %d)", statementID);
		return NULL;
	}
	return &it->second;
}

static bool GetPreparedParameter(CPreparedStatementTemplate *statement, unsigned int parameterID, CMySQLQuery::s_StatementParameter *&parameter, const char *function)
{
	if (parameterID > 1023)
	{
		CLog::Get()->LogFunction(LOG_ERROR, function, "parameter index must be between 0 and 1023");
		return false;
	}
	if (statement->Parameters.size() <= parameterID)
		statement->Parameters.resize(parameterID + 1);
	parameter = &statement->Parameters[parameterID];
	return true;
}

//native mysql_stmt_bind_int(MySQLStatement:statement, parameter, value);
AMX_DECLARE_NATIVE(Native::mysql_stmt_bind_int)
{
	CPreparedStatementTemplate *statement = GetPreparedStatement(params[1], "mysql_stmt_bind_int");
	CMySQLQuery::s_StatementParameter *parameter = NULL;
	if (statement == NULL || !GetPreparedParameter(statement, params[2], parameter, "mysql_stmt_bind_int"))
		return 0;
	parameter->Type = CMySQLQuery::s_StatementParameter::TYPE_INTEGER;
	parameter->Integer = params[3];
	parameter->String.clear();
	return 1;
}

//native mysql_stmt_bind_float(MySQLStatement:statement, parameter, Float:value);
AMX_DECLARE_NATIVE(Native::mysql_stmt_bind_float)
{
	CPreparedStatementTemplate *statement = GetPreparedStatement(params[1], "mysql_stmt_bind_float");
	CMySQLQuery::s_StatementParameter *parameter = NULL;
	if (statement == NULL || !GetPreparedParameter(statement, params[2], parameter, "mysql_stmt_bind_float"))
		return 0;
	parameter->Type = CMySQLQuery::s_StatementParameter::TYPE_FLOAT;
	parameter->Float = amx_ctof(params[3]);
	parameter->String.clear();
	return 1;
}

//native mysql_stmt_bind_string(MySQLStatement:statement, parameter, const value[]);
AMX_DECLARE_NATIVE(Native::mysql_stmt_bind_string)
{
	CPreparedStatementTemplate *statement = GetPreparedStatement(params[1], "mysql_stmt_bind_string");
	CMySQLQuery::s_StatementParameter *parameter = NULL;
	if (statement == NULL || !GetPreparedParameter(statement, params[2], parameter, "mysql_stmt_bind_string"))
		return 0;
	const char *value = NULL;
	amx_StrParam(amx, params[3], value);
	parameter->Type = CMySQLQuery::s_StatementParameter::TYPE_STRING;
	parameter->String = value != NULL ? value : "";
	return 1;
}

//native mysql_stmt_execute(MySQLStatement:statement, callback[] = "", format[] = "", {Float,_}:...);
AMX_DECLARE_NATIVE(Native::mysql_stmt_execute)
{
	static const int ConstParamCount = 3;
	CPreparedStatementTemplate *statement = GetPreparedStatement(params[1], "mysql_stmt_execute");
	if (statement == NULL)
		return 0;
	if (!CMySQLHandle::IsValid(statement->ConnectionID))
		return CLog::Get()->LogFunction(LOG_ERROR, "mysql_stmt_execute", "connection handle is no longer valid");

	const char *callbackName = NULL;
	const char *callbackFormat = NULL;
	amx_StrParam(amx, params[2], callbackName);
	amx_StrParam(amx, params[3], callbackFormat);
	if (!CCallback::Get()->CheckCallbackFormat("mysql_stmt_execute", callbackFormat, amx, params, ConstParamCount))
		return 0;

	std::unique_ptr<CMySQLQuery> query(new CMySQLQuery);
	CCallback::Get()->BindOwner(query.get(), amx);
	query->Query = statement->Query;
	query->StatementParameters = statement->Parameters;
	query->IsPreparedStatement = true;
	query->Callback.Name = callbackName != NULL ? callbackName : string();
	if (callbackFormat != NULL)
		CCallback::Get()->FillCallbackParams(query->Callback.Params, callbackFormat, amx, params, ConstParamCount);
	query->Handle = CMySQLHandle::GetHandle(statement->ConnectionID);
	if (CMySQLHandle *target = query->Handle; target->QueueQuery(std::move(query)))
		return 1;
	return 0;
}

//native mysql_stmt_close(MySQLStatement:statement);
AMX_DECLARE_NATIVE(Native::mysql_stmt_close)
{
	std::map<unsigned int, CPreparedStatementTemplate>::iterator statement = PreparedStatements.find(params[1]);
	if (statement == PreparedStatements.end())
		return CLog::Get()->LogFunction(LOG_ERROR, "mysql_stmt_close", "invalid prepared statement handle (id: %d)", params[1]);
	PreparedStatements.erase(statement);
	return 1;
}

//native MySQLTransaction:mysql_transaction_begin(connectionHandle = 1);
AMX_DECLARE_NATIVE(Native::mysql_transaction_begin)
{
	const unsigned int connectionID = params[1];
	if (!CMySQLHandle::IsValid(connectionID))
		return ERROR_INVALID_CONNECTION_HANDLE("mysql_transaction_begin", connectionID);
	const unsigned int transactionID = GetNextFreeId(Transactions, NextTransactionID);
	CTransactionTemplate transaction;
	transaction.ConnectionID = connectionID;
	Transactions.insert(std::make_pair(transactionID, transaction));
	return static_cast<cell>(transactionID);
}

static CTransactionTemplate *GetTransaction(unsigned int transactionID, const char *function)
{
	std::map<unsigned int, CTransactionTemplate>::iterator it = Transactions.find(transactionID);
	if (it == Transactions.end())
	{
		CLog::Get()->LogFunction(LOG_ERROR, function, "invalid transaction handle (id: %d)", transactionID);
		return NULL;
	}
	return &it->second;
}

//native mysql_transaction_query(MySQLTransaction:transaction, const query[]);
AMX_DECLARE_NATIVE(Native::mysql_transaction_query)
{
	CTransactionTemplate *transaction = GetTransaction(params[1], "mysql_transaction_query");
	if (transaction == NULL)
		return 0;
	const char *queryText = NULL;
	amx_StrParam(amx, params[2], queryText);
	if (queryText == NULL || *queryText == '\0')
		return CLog::Get()->LogFunction(LOG_ERROR, "mysql_transaction_query", "query must not be empty");
	transaction->Queries.push_back(queryText);
	return 1;
}

//native mysql_transaction_commit(MySQLTransaction:transaction, callback[] = "", format[] = "", {Float,_}:...);
AMX_DECLARE_NATIVE(Native::mysql_transaction_commit)
{
	static const int ConstParamCount = 3;
	std::map<unsigned int, CTransactionTemplate>::iterator it = Transactions.find(params[1]);
	if (it == Transactions.end())
		return CLog::Get()->LogFunction(LOG_ERROR, "mysql_transaction_commit", "invalid transaction handle (id: %d)", params[1]);
	if (!CMySQLHandle::IsValid(it->second.ConnectionID))
		return CLog::Get()->LogFunction(LOG_ERROR, "mysql_transaction_commit", "connection handle is no longer valid");
	if (it->second.Queries.empty())
		return CLog::Get()->LogFunction(LOG_ERROR, "mysql_transaction_commit", "transaction has no queries");

	const char *callbackName = NULL;
	const char *callbackFormat = NULL;
	amx_StrParam(amx, params[2], callbackName);
	amx_StrParam(amx, params[3], callbackFormat);
	if (!CCallback::Get()->CheckCallbackFormat("mysql_transaction_commit", callbackFormat, amx, params, ConstParamCount))
		return 0;

	std::unique_ptr<CMySQLQuery> query(new CMySQLQuery);
	CCallback::Get()->BindOwner(query.get(), amx);
	query->Query = "transaction";
	query->TransactionQueries = it->second.Queries;
	query->IsTransaction = true;
	query->Callback.Name = callbackName != NULL ? callbackName : string();
	if (callbackFormat != NULL)
		CCallback::Get()->FillCallbackParams(query->Callback.Params, callbackFormat, amx, params, ConstParamCount);
	query->Handle = CMySQLHandle::GetHandle(it->second.ConnectionID);
	if (CMySQLHandle *target = query->Handle; target->QueueQuery(std::move(query)))
	{
		Transactions.erase(it);
		return 1;
	}
	return 0;
}

//native mysql_transaction_rollback(MySQLTransaction:transaction);
AMX_DECLARE_NATIVE(Native::mysql_transaction_rollback)
{
	std::map<unsigned int, CTransactionTemplate>::iterator it = Transactions.find(params[1]);
	if (it == Transactions.end())
		return CLog::Get()->LogFunction(LOG_ERROR, "mysql_transaction_rollback", "invalid transaction handle (id: %d)", params[1]);
	Transactions.erase(it);
	return 1;
}

//native mysql_tquery_file(connectionHandle, const file_path[], callback[] = "", format[] = "", {Float,_}:...);
AMX_DECLARE_NATIVE(Native::mysql_tquery_file)
{
	static const int ConstParamCount = 4;
	const unsigned int connectionID = params[1];
	const char *fileName = NULL, *callbackName = NULL, *callbackFormat = NULL;
	amx_StrParam(amx, params[2], fileName);
	amx_StrParam(amx, params[3], callbackName);
	amx_StrParam(amx, params[4], callbackFormat);

	if (!CMySQLHandle::IsValid(connectionID))
		return ERROR_INVALID_CONNECTION_HANDLE("mysql_tquery_file", connectionID);
	if (fileName == NULL || string(fileName).find("..") != string::npos || string(fileName).find_first_of("/\\") != string::npos)
		return CLog::Get()->LogFunction(LOG_ERROR, "mysql_tquery_file", "file must be inside scriptfiles");
	if (!CCallback::Get()->CheckCallbackFormat("mysql_tquery_file", callbackFormat, amx, params, ConstParamCount))
		return 0;

	vector<string> queries;
	const string path = string("scriptfiles/") + fileName;
	if (!ParseQueriesFromFile(path, queries) || queries.empty())
		return CLog::Get()->LogFunction(LOG_ERROR, "mysql_tquery_file", "unable to parse queries from %s", path.c_str());

	CMySQLHandle *handle = CMySQLHandle::GetHandle(connectionID);
	for (size_t index = 0; index < queries.size(); ++index)
	{
		std::unique_ptr<CMySQLQuery> query(new CMySQLQuery);
		CCallback::Get()->BindOwner(query.get(), amx);
		query->Query = queries[index];
		query->Handle = handle;
		if (index + 1 == queries.size())
		{
			query->Callback.Name = callbackName != NULL ? callbackName : "";
			if (callbackFormat != NULL)
				CCallback::Get()->FillCallbackParams(query->Callback.Params, callbackFormat, amx, params, ConstParamCount);
		}
		if (!handle->QueueQuery(std::move(query)))
			return 0;
	}

	CLog::Get()->LogFunction(LOG_DEBUG, "mysql_tquery_file", "queued %d queries from %s", static_cast<int>(queries.size()), path.c_str());
	return 1;
}

//native Cache:mysql_query_file(connectionHandle, const file_path[], bool:use_cache = false);
AMX_DECLARE_NATIVE(Native::mysql_query_file)
{
	const unsigned int connectionID = params[1];
	const char *fileName = NULL;
	amx_StrParam(amx, params[2], fileName);
	const bool useCache = params[3] != 0;

	if (!CMySQLHandle::IsValid(connectionID))
		return ERROR_INVALID_CONNECTION_HANDLE("mysql_query_file", connectionID);
	if (fileName == NULL || string(fileName).find("..") != string::npos || string(fileName).find_first_of("/\\") != string::npos)
		return CLog::Get()->LogFunction(LOG_ERROR, "mysql_query_file", "file must be inside scriptfiles");

	vector<string> queries;
	const string path = string("scriptfiles/") + fileName;
	if (!ParseQueriesFromFile(path, queries) || queries.empty())
		return CLog::Get()->LogFunction(LOG_ERROR, "mysql_query_file", "unable to parse queries from %s", path.c_str());

	CMySQLHandle *handle = CMySQLHandle::GetHandle(connectionID);
	int resultID = 0;
	for (size_t index = 0; index < queries.size(); ++index)
	{
		CMySQLQuery query;
		query.Query = queries[index];
		query.Handle = handle;
		query.Unthreaded = true;
		if (!query.Execute(handle->GetMainConnection()->GetMysqlPtr()))
			return 0;

		if (index + 1 == queries.size() && useCache)
		{
			handle->SetActiveResult(query.Result);
			resultID = handle->SaveActiveResult();
			query.Result = NULL;
		}
	}

	CLog::Get()->LogFunction(LOG_DEBUG, "mysql_query_file", "executed %d queries from %s", static_cast<int>(queries.size()), path.c_str());
	return static_cast<cell>(resultID);
}


// native mysql_format(connectionHandle, output[], len, format[], {Float,_}:...);
AMX_DECLARE_NATIVE(Native::mysql_format)
{
	const unsigned int connection_id = params[1];
	const int dest_len = params[3];
	const char *format_str = NULL;
	amx_StrParam(amx, params[4], format_str);

	if(CLog::Get()->IsLogLevel(LOG_DEBUG))
	{
		string short_format(format_str == NULL ? "" : format_str);
		if(MySQLOptions.Log_TruncateData == true && short_format.length() > 128)
		{
			short_format.erase(128, short_format.length());
			short_format.append("...");
		}
		CLog::Get()->LogFunction(LOG_DEBUG, "mysql_format", "connection: %d, len: %d, format: \"%s\"", connection_id, dest_len, short_format.c_str());
	}

	if (format_str == NULL || dest_len < 0)
		return 0;

	if(!CMySQLHandle::IsValid(connection_id))
		return ERROR_INVALID_CONNECTION_HANDLE("mysql_format", connection_id);
	

	CMySQLHandle *Handle = CMySQLHandle::GetHandle(connection_id);

	char *output_str = (char *)calloc(dest_len * 2, sizeof(char)); //*2 just for safety, what if user specified wrong dest_len?
	char *org_output_str = output_str;

	const unsigned int 
		first_param_idx = 5,
		num_args = (params[0] / sizeof(cell)),
		num_dyn_args = num_args - (first_param_idx - 1);
	unsigned int param_counter = 0;

	for( ; *format_str != '\0'; ++format_str)
	{
		if ((output_str - org_output_str + 1) >= dest_len)
		{
			CLog::Get()->LogFunction(LOG_ERROR, "mysql_format", "destination size is too small");
			break;
		}
		
		if(*format_str == '%')
		{
			++format_str;

			if(*format_str == '%')
			{
				*output_str = '%';
				++output_str;
				continue;
			}

			if(param_counter >= num_dyn_args)
			{
				CLog::Get()->LogFunction(LOG_ERROR, "mysql_format", "no value for specifier \"%%%c\" available", *format_str);
				continue;
			}

			bool SpaceWidth = true;
			int Width = -1;
			int Precision = -1;
			
			if(*format_str == '0')
			{
				SpaceWidth = false;
				++format_str;
			}
			if(*format_str > '0' && *format_str <= '9')
			{
				Width = 0;
				while(*format_str >= '0' && *format_str <= '9')
				{
					Width *= 10;
					Width += *format_str - '0';
					++format_str;
				}
			}

			if(*format_str == '.')
			{
				++format_str;
				Precision = *format_str - '0';
				++format_str;
			}

			cell *amx_address = NULL;
			amx_GetAddr(amx, params[first_param_idx + param_counter], &amx_address);
			
			switch (*format_str)
			{
				case 'i': 
				case 'I':
				case 'd': 
				case 'D':
				{
					char int_str[13];
					ConvertIntToStr<10>(*amx_address, int_str);
					size_t int_str_len = strlen(int_str);
					int complete_len = Width > static_cast<int>(int_str_len) ? Width : static_cast<int>(int_str_len);

					if ((complete_len + output_str - org_output_str) < dest_len)
					{
						for (int len = static_cast<int>(int_str_len); Width > len; ++len)
						{
							*output_str = SpaceWidth ? ' ' : '0';
							++output_str;
						}

						memcpy(output_str, int_str, int_str_len);
						output_str += int_str_len;
					}
					break;
				}
				case 'z': 
				case 'Z':
				case 's': 
				case 'S':
				{
					char *str_buf = NULL;
					amx_StrParam(amx, params[first_param_idx + param_counter], str_buf);
					if(str_buf != NULL)
					{
						size_t str_buf_len = strlen(str_buf);
						if ((str_buf_len + output_str - org_output_str) < dest_len)
						{
							memcpy(output_str, str_buf, str_buf_len);
							output_str += str_buf_len;
						}
					}
					break;
				}
				case 'f':
				case 'F':
				{
					float float_val = amx_ctof(*amx_address);
					char 
						float_str[84 + 1],
						spec_buf[13];

					ConvertFloatToStr(float_val, float_str);
					ConvertIntToStr<10>(static_cast<int>(float_val >= 0.0f ? floor(float_val) : ceil(float_val)), spec_buf);

					size_t
						float_str_len = strlen(float_str),
						spec_buf_len = strlen(spec_buf);
					int	complete_len = float_str_len;

					if (float_val < 0.0f && spec_buf[0] != '-')
						spec_buf_len++;

					if (Width > static_cast<int>(spec_buf_len))
						complete_len += (Width - static_cast<int>(spec_buf_len));

					if ((complete_len + output_str - org_output_str) < dest_len)
					{
						for (int len = spec_buf_len; Width > len; ++len)
						{
							*output_str = SpaceWidth ? ' ' : '0';
							++output_str;
						}

						if (Precision <= 9 && Precision >= 0)
						{
							memcpy(output_str, float_str, spec_buf_len);
							output_str += spec_buf_len;

							for (size_t c = 0; c < static_cast<size_t>(Precision); ++c)
							{
								if (c == 0)
								{
									*output_str = '.';
									++output_str;
								}

								if ((spec_buf_len + c + 1) >= float_str_len)
									*output_str = '0';
								else
									*output_str = float_str[spec_buf_len + c + 1];
								++output_str;
							}
						}
						else
						{
							memcpy(output_str, float_str, float_str_len);
							output_str += float_str_len;
						}
					}
					break;
				}
				case 'e': 
				case 'E':
				{
					char *str_buf = NULL;
					amx_StrParam(amx, params[first_param_idx + param_counter], str_buf);
					if(str_buf != NULL)
					{
						string escaped_str;
						Handle->GetMainConnection()->EscapeString(str_buf, escaped_str);

						if ((escaped_str.length() + output_str - org_output_str) < dest_len)
						{
							memcpy(output_str, escaped_str.c_str(), escaped_str.length());
							output_str += escaped_str.length();
						}
					}
					break;
				}
				case 'X':
				{
					char hex_str[17];
					memset(hex_str, 0, 17);
					ConvertIntToStr<16>(*amx_address, hex_str);

					size_t hex_str_len = strlen(hex_str);
					if ((hex_str_len + output_str - org_output_str) < dest_len)
					{
						for (size_t c = 0; c < hex_str_len; ++c)
						{
							if (hex_str[c] >= 'a' && hex_str[c] <= 'f')
								hex_str[c] = toupper(hex_str[c]);

							*output_str = hex_str[c];
							++output_str;
						}
					}
					break;
				}
				case 'x':
				{
					char hex_str[17];
					memset(hex_str, 0, 17);
					ConvertIntToStr<16>(*amx_address, hex_str);

					size_t hex_str_len = strlen(hex_str);
					if ((hex_str_len + output_str - org_output_str) < dest_len)
					{
						memcpy(output_str, hex_str, hex_str_len);
						output_str += hex_str_len;
					}
					break;
				}
				case 'b':
				case 'B':
				{
					char bin_str[33];
					memset(bin_str, 0, 33);
					ConvertIntToStr<2>(*amx_address, bin_str);
					
					size_t bin_str_len = strlen(bin_str);
					if ((bin_str_len + output_str - org_output_str) < dest_len)
					{
						memcpy(output_str, bin_str, bin_str_len);
						output_str += bin_str_len;
					}
					break;
				}
				default:
					CLog::Get()->LogFunction(LOG_ERROR, "mysql_format", "invalid format specifier \"%%%c\"", *format_str);

			}
			param_counter++;
		}
		else 
		{
			*output_str = *format_str;
			++output_str;
		}
	}
	
	*output_str = '\0';
	amx_SetCString(amx, params[2], org_output_str, dest_len);
	free(org_output_str);
	return static_cast<cell>(output_str-org_output_str);
}

//native mysql_set_charset(charset[], connectionHandle = 1);
AMX_DECLARE_NATIVE(Native::mysql_set_charset)
{
	const unsigned int connection_id = params[2];
	const char *charset = NULL;
	amx_StrParam(amx, params[1], charset);
	CLog::Get()->LogFunction(LOG_DEBUG, "mysql_set_charset", "charset: \"%s\", connection: %d", charset, connection_id);

	if(charset == NULL)
		return 0;

	if(!CMySQLHandle::IsValid(connection_id))
		return ERROR_INVALID_CONNECTION_HANDLE("mysql_set_charset", connection_id);


	CMySQLHandle::GetHandle(connection_id)->ExecuteOnConnections([value = string(charset)](CMySQLConnection *connection) { connection->SetCharset(value); });
	return 1;
}

//native mysql_get_charset(destination[], connectionHandle = 1, max_len=sizeof(destination));
AMX_DECLARE_NATIVE(Native::mysql_get_charset)
{
	const unsigned int connection_id = params[2];
	const unsigned int max_size = params[3];
	CLog::Get()->LogFunction(LOG_DEBUG, "mysql_get_charset", "connection: %d, max_len: %d", connection_id, max_size);

	if(!CMySQLHandle::IsValid(connection_id))
		return ERROR_INVALID_CONNECTION_HANDLE("mysql_get_charset", connection_id);


	MYSQL *connection = CMySQLHandle::GetHandle(connection_id)->GetMainConnection()->GetMysqlPtr();
	if (connection == NULL)
		return CLog::Get()->LogFunction(LOG_ERROR, "mysql_get_charset", "connection is not initialized");

	const char *charset = mysql_character_set_name(connection);
	amx_SetCString(amx, params[1], charset == NULL ? "NULL" : charset, max_size);
	return 1;
}

//native mysql_escape_string(const source[], destination[], connectionHandle = 1, max_len=sizeof(destination));
AMX_DECLARE_NATIVE(Native::mysql_escape_string)
{
	const unsigned int connection_id = params[3];
	const char *source_str = NULL;
	amx_StrParam(amx, params[1], source_str);
	const unsigned int max_size = params[4];

	if(CLog::Get()->IsLogLevel(LOG_DEBUG))
	{
		string short_src(source_str == NULL ? "" : source_str);
		if(short_src.length() > 128)
		{
			short_src.erase(128, short_src.length());
			short_src.append("...");
		}
		CLog::Get()->LogFunction(LOG_DEBUG, "mysql_escape_string", "source: \"%s\", connection: %d, max_len: %d", short_src.c_str(), connection_id, max_size);
	}

	if(!CMySQLHandle::IsValid(connection_id))
		return ERROR_INVALID_CONNECTION_HANDLE("mysql_escape_string", connection_id);
	

	string escaped_str;
	if(source_str != NULL) 
	{
		if(strlen(source_str) >= max_size)
			return CLog::Get()->LogFunction(LOG_ERROR, "mysql_escape_string", "destination size is too small (must be at least as big as source) (Query: \"%s\")", source_str);
		
		CMySQLHandle::GetHandle(connection_id)->GetMainConnection()->EscapeString(source_str, escaped_str);
	}

	amx_SetCString(amx, params[2], escaped_str.c_str(), max_size);
	return static_cast<cell>(escaped_str.length());
}

//native mysql_stat(destination[], connectionHandle = 1, max_len=sizeof(destination));
AMX_DECLARE_NATIVE(Native::mysql_stat)
{
	const unsigned int connection_id = params[2];
	const unsigned int max_size = params[3];
	CLog::Get()->LogFunction(LOG_DEBUG, "mysql_stat", "connection: %d, max_len: %d", connection_id, max_size);

	if(!CMySQLHandle::IsValid(connection_id))
		return ERROR_INVALID_CONNECTION_HANDLE("mysql_stat", connection_id);
	

	CMySQLConnection *connection = CMySQLHandle::GetHandle(connection_id)->GetMainConnection();
	if (connection->GetMysqlPtr() == NULL || !connection->IsConnected())
		return CLog::Get()->LogFunction(LOG_ERROR, "mysql_stat", "not connected");

	const char *stat_str = mysql_stat(connection->GetMysqlPtr());

	amx_SetCString(amx, params[1], stat_str == NULL ? "NULL" : stat_str, max_size);
	return 1;
}

//native mysql_errno(connectionHandle = 1);
AMX_DECLARE_NATIVE(Native::mysql_errno)
{
	const unsigned int connection_id = params[1];
	CLog::Get()->LogFunction(LOG_DEBUG, "mysql_errno", "connection: %d", connection_id);

	if(!CMySQLHandle::IsValid(connection_id))
	{
		ERROR_INVALID_CONNECTION_HANDLE("mysql_errno", connection_id);
		return -1; //don't return 0 since it means that there are no errors
	}
	return static_cast<cell>(mysql_errno(CMySQLHandle::GetHandle(connection_id)->GetMainConnection()->GetMysqlPtr()));
}

//native mysql_error(destination[], connectionHandle = 1, max_len = sizeof(destination));
AMX_DECLARE_NATIVE(Native::mysql_error)
{
	const unsigned int connectionID = params[2];
	const unsigned int maxSize = params[3];
	if (!CMySQLHandle::IsValid(connectionID))
		return ERROR_INVALID_CONNECTION_HANDLE("mysql_error", connectionID);

	MYSQL *connection = CMySQLHandle::GetHandle(connectionID)->GetMainConnection()->GetMysqlPtr();
	if (connection == NULL)
		return CLog::Get()->LogFunction(LOG_ERROR, "mysql_error", "connection is not initialized");

	const char *error = mysql_error(connection);
	amx_SetCString(amx, params[1], error != NULL ? error : "", maxSize);
	return 1;
}

//native mysql_log(loglevel, logtype);
AMX_DECLARE_NATIVE(Native::mysql_log)
{
	if(params[1] < 0)
		return 0;

	CLog::Get()->SetLogLevel(params[1]);
	CLog::Get()->SetLogType(params[2]);
	return 1;
}
