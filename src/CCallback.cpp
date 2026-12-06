#include "main.h"
#include "CCallback.h"

#include <algorithm>
#include <cstring>
#include "CMySQLHandle.h"
#include "CMySQLQuery.h"
#include "CMySQLResult.h"
#include "COrm.h"
#include "CLog.h"
#include "misc.h"



CCallback *CCallback::m_Instance = new CCallback;

static double Milliseconds(std::chrono::steady_clock::duration duration)
{
	return std::chrono::duration<double, std::milli>(duration).count();
}

CCallback::~CCallback() = default;

void CCallback::QueueQuery(std::unique_ptr<CMySQLQuery> query)
{
	std::lock_guard<std::mutex> lock(m_CallbackQueueMtx);
	m_CallbackQueue.push_back(std::move(query));
}

// Pops one entry at a time and never holds the lock while a callback runs:
// a callback may call mysql_close(), which re-enters ClearByHandle().
std::unique_ptr<CMySQLQuery> CCallback::PopQuery()
{
	std::lock_guard<std::mutex> lock(m_CallbackQueueMtx);
	if (m_CallbackQueue.empty())
		return nullptr;
	std::unique_ptr<CMySQLQuery> query = std::move(m_CallbackQueue.front());
	m_CallbackQueue.pop_front();
	return query;
}

void CCallback::BindOwner(CMySQLQuery *query, AMX *amx)
{
	query->Callback.Owner = amx;
	auto owner = m_AmxList.find(amx);
	if (owner != m_AmxList.end())
		query->Callback.Lifetime = owner->second;
}

void CCallback::ProcessCallbacks() 
{
	while (std::unique_ptr<CMySQLQuery> query = PopQuery())
	{
		const bool trace = CLog::Get()->IsLogLevel(LOG_DEBUG);
		// ORM destruction/script unload cancels application, not SQL already sent.
		if (query->Orm.Cancelled() || (query->Callback.Owner != NULL && query->Callback.Lifetime.expired()))
		{
			if (trace)
				CLog::Get()->LogFunction(LOG_DEBUG, "CCallback::ProcessCallbacks", "%s discarded: %s",
					query->Tag().c_str(), query->Orm.Cancelled() ? "ORM object was destroyed" : "script was unloaded");
			continue;
		}
		const std::chrono::steady_clock::time_point picked = std::chrono::steady_clock::now();
		if (query->Orm.Object != NULL)
		{
			switch (query->Orm.Type)
			{
			case ORM_QUERYTYPE_SELECT:
				query->Orm.Object->ApplySelectResult(query->Result);
				break;

			case ORM_QUERYTYPE_INSERT:
				query->Orm.Object->ApplyInsertResult(query->Result);
				break;
			}
		}

		if (query->Callback.Name.empty())
		{
			if (trace)
				CLog::Get()->LogFunction(LOG_DEBUG, "CCallback::ProcessCallbacks", "%s done without callback, %.3f ms after it finished",
					query->Tag().c_str(), Milliseconds(picked - query->Trace.Finished));
		}
		else
		{
			const bool pass_by_ref = (query->Callback.Name.find("FJ37DH3JG") != string::npos);
			if (query->Callback.Owner != NULL && !query->Callback.Lifetime.expired())
			{
				AMX *amx = query->Callback.Owner;
				int amx_index = -1;

				if (amx_FindPublic(amx, query->Callback.Name.c_str(), &amx_index) != AMX_ERR_NONE || amx_index < 0)
				{
					// OnQueryError is optional; the error itself is already logged.
					if (query->Callback.Name != "OnQueryError")
						CLog::Get()->LogFunction(LOG_WARNING, "CCallback::ProcessCallbacks", "%s: callback \"%s\" does not exist in the script",
							query->Tag().c_str(), query->Callback.Name.c_str());
				}
				else
				{
					if (trace)
						CLog::Get()->LogFunction(LOG_DEBUG, "CCallback::ProcessCallbacks", "%s calling \"%s\", %.3f ms after the query finished",
							query->Tag().c_str(), query->Callback.Name.c_str(), Milliseconds(picked - query->Trace.Finished));
					cell amx_mem_addr = -1;
					CLog::Get()->StartCallback(query->Callback.Name.c_str());

					while (!query->Callback.Params.empty())
					{
						std::variant<cell, string, std::vector<cell> > value = std::move(query->Callback.Params.top());
						if (cell *number = std::get_if<cell>(&value))
						{
							if (pass_by_ref)
							{
								cell tmp_addr;
								amx_PushArray(amx, &tmp_addr, NULL, number, 1);
								if (amx_mem_addr < 0)
									amx_mem_addr = tmp_addr;
							}
							else
								amx_Push(amx, *number);
						}
						else if (std::vector<cell> *array = std::get_if<std::vector<cell> >(&value))
						{
							cell tmp_addr;
							amx_PushArray(amx, &tmp_addr, NULL, array->data(), static_cast<int>(array->size()));
							if (amx_mem_addr < 0)
								amx_mem_addr = tmp_addr;
						}
						else
						{
							cell tmp_addr;
							amx_PushString(amx, &tmp_addr, NULL, std::get<string>(value).c_str(), 0, 0);
							if (amx_mem_addr < 0)
								amx_mem_addr = tmp_addr;
						}

						query->Callback.Params.pop();
					}

					query->Handle->SetActiveResult(query->Result);
					query->Result = NULL;

					const std::weak_ptr<void> handleLifetime = query->Handle->GetLifetime();
					cell amx_ret;
					amx_Exec(amx, &amx_ret, amx_index);
					if (!query->Callback.Lifetime.expired() && amx_mem_addr >= 0)
						amx_Release(amx, amx_mem_addr);

					if (!handleLifetime.expired())
					{
						if (!query->Handle->IsActiveResultSaved())
							delete query->Handle->GetActiveResult();
						query->Handle->SetActiveResult(static_cast<CMySQLResult *>(NULL));
					}

					CLog::Get()->EndCallback();
					if (trace)
					{
						const std::chrono::steady_clock::time_point done = std::chrono::steady_clock::now();
						CLog::Get()->LogFunction(LOG_DEBUG, "CCallback::ProcessCallbacks", "%s callback took %.3f ms (%.3f ms since queued)",
							query->Tag().c_str(), Milliseconds(done - picked), Milliseconds(done - query->Trace.Queued));
					}
				}
			}
		}

	}
}


void CCallback::FillCallbackParams(stack< std::variant<cell, string, std::vector<cell> > > &dest, const char *format, AMX* amx, cell* params, const int ConstParamCount)
{
	if (format == NULL || !(*format))
		return ;

	unsigned int ParamIdx = 1;
	cell *AddressPtr = NULL;

	do
	{
		char *StrBuf = NULL;
		switch (*format)
		{
			case 'd':
			case 'i':
			case 'f':
			case 'b':
				amx_GetAddr(amx, params[ConstParamCount + ParamIdx], &AddressPtr);
				dest.push(*AddressPtr);
				break;
			case 'a':
			{
				// CheckCallbackFormat made sure the size follows and the
				// whole array lies inside the script's memory.
				cell *size_ptr = NULL;
				amx_GetAddr(amx, params[ConstParamCount + ParamIdx + 1], &size_ptr);
				amx_GetAddr(amx, params[ConstParamCount + ParamIdx], &AddressPtr);
				const size_t size = static_cast<size_t>(*size_ptr);
				// amx_PushArray needs at least one cell; the script still gets the real size.
				std::vector<cell> array(size > 0 ? size : 1, 0);
				if (size > 0)
					std::copy(AddressPtr, AddressPtr + size, array.begin());
				dest.push(std::move(array));
				break;
			}
			case 'z':
			case 's':
				amx_StrParam(amx, params[ConstParamCount + ParamIdx], StrBuf);
				dest.push(StrBuf == NULL ? string() : string(StrBuf));
				break;
			default:
				dest.push(string("NULL"));
		}
		ParamIdx++;
	} while (*(++format));
}

bool CCallback::CheckCallbackFormat(const char *native, const char *format, AMX *amx, cell *params, const int ConstParamCount)
{
	if (format == NULL)
		return true;

	const size_t length = strlen(format);
	if (length != static_cast<size_t>((params[0] / static_cast<cell>(sizeof(cell))) - ConstParamCount))
	{
		CLog::Get()->LogFunction(LOG_ERROR, native, "callback parameter count does not match format specifier length");
		return false;
	}

	for (size_t i = 0; i < length; ++i)
	{
		if (format[i] != 'a')
			continue;
		if (i + 1 >= length || (format[i + 1] != 'd' && format[i + 1] != 'i'))
		{
			CLog::Get()->LogFunction(LOG_ERROR, native, "callback format specifier 'a' must be followed by 'd' or 'i' holding the array size");
			return false;
		}

		cell *size_ptr = NULL;
		if (amx_GetAddr(amx, params[ConstParamCount + i + 2], &size_ptr) != AMX_ERR_NONE || size_ptr == NULL)
		{
			CLog::Get()->LogFunction(LOG_ERROR, native, "invalid callback array size argument");
			return false;
		}
		const cell size = *size_ptr;
		if (size < 0 || size > MAX_CALLBACK_ARRAY_SIZE)
		{
			CLog::Get()->LogFunction(LOG_ERROR, native, "invalid callback array size (%d, allowed 0 to %d)", size, MAX_CALLBACK_ARRAY_SIZE);
			return false;
		}

		// Both ends of the array must be valid script memory.
		const cell array_addr = params[ConstParamCount + i + 1];
		cell *first = NULL, *last = NULL;
		if (amx_GetAddr(amx, array_addr, &first) != AMX_ERR_NONE || first == NULL
			|| (size > 0 && (amx_GetAddr(amx, array_addr + (size - 1) * static_cast<cell>(sizeof(cell)), &last) != AMX_ERR_NONE || last == NULL)))
		{
			CLog::Get()->LogFunction(LOG_ERROR, native, "callback array of size %d does not fit in script memory", size);
			return false;
		}
	}
	return true;
}

void CCallback::ClearByHandle(CMySQLHandle *handle)
{
	// Destroyed after the lock is released: a query's destructor may log.
	std::deque<std::unique_ptr<CMySQLQuery> > removed;
	std::lock_guard<std::mutex> lock(m_CallbackQueueMtx);
	for (auto it = m_CallbackQueue.begin(); it != m_CallbackQueue.end();)
	{
		if ((*it)->Handle == handle)
		{
			removed.push_back(std::move(*it));
			it = m_CallbackQueue.erase(it);
		}
		else
			++it;
	}
}
