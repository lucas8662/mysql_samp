#pragma once
#ifndef INC_CSCRIPTING_H
#define INC_CSCRIPTING_H


#include "main.h"

#define AMX_DECLARE_NATIVE(native) \
	cell AMX_NATIVE_CALL native(AMX *amx, cell *params)

#define AMX_DEFINE_NATIVE(native) \
	{#native, Native::native},


namespace Native 
{
	//ORM natives
	AMX_DECLARE_NATIVE(orm_create);
	AMX_DECLARE_NATIVE(orm_destroy);

	AMX_DECLARE_NATIVE(orm_errno);
	
	AMX_DECLARE_NATIVE(orm_select);
	AMX_DECLARE_NATIVE(orm_update);
	AMX_DECLARE_NATIVE(orm_insert);
	AMX_DECLARE_NATIVE(orm_delete);

	AMX_DECLARE_NATIVE(orm_save);
	
	AMX_DECLARE_NATIVE(orm_apply_cache);

	AMX_DECLARE_NATIVE(orm_addvar_int);
	AMX_DECLARE_NATIVE(orm_addvar_float);
	AMX_DECLARE_NATIVE(orm_addvar_string);
	AMX_DECLARE_NATIVE(orm_delvar);
	AMX_DECLARE_NATIVE(orm_setkey);
	AMX_DECLARE_NATIVE(orm_clear_vars);


	//MySQL natives
	AMX_DECLARE_NATIVE(mysql_log);
	AMX_DECLARE_NATIVE(mysql_connect);
	AMX_DECLARE_NATIVE(mysql_connect_ssl);
	AMX_DECLARE_NATIVE(mysql_connect_file);
	AMX_DECLARE_NATIVE(mysql_close);
	AMX_DECLARE_NATIVE(mysql_reconnect);

	AMX_DECLARE_NATIVE(mysql_unprocessed_queries);
	AMX_DECLARE_NATIVE(mysql_current_handle);
	AMX_DECLARE_NATIVE(mysql_option);

	AMX_DECLARE_NATIVE(mysql_errno);
	AMX_DECLARE_NATIVE(mysql_error);
	AMX_DECLARE_NATIVE(mysql_escape_string);
	AMX_DECLARE_NATIVE(mysql_format);
	AMX_DECLARE_NATIVE(mysql_pquery);
	AMX_DECLARE_NATIVE(mysql_tquery);
	AMX_DECLARE_NATIVE(mysql_query);
	AMX_DECLARE_NATIVE(mysql_tquery_file);
	AMX_DECLARE_NATIVE(mysql_query_file);

	AMX_DECLARE_NATIVE(mysql_stmt_prepare);
	AMX_DECLARE_NATIVE(mysql_stmt_bind_int);
	AMX_DECLARE_NATIVE(mysql_stmt_bind_float);
	AMX_DECLARE_NATIVE(mysql_stmt_bind_string);
	AMX_DECLARE_NATIVE(mysql_stmt_execute);
	AMX_DECLARE_NATIVE(mysql_stmt_close);

	AMX_DECLARE_NATIVE(mysql_transaction_begin);
	AMX_DECLARE_NATIVE(mysql_transaction_query);
	AMX_DECLARE_NATIVE(mysql_transaction_commit);
	AMX_DECLARE_NATIVE(mysql_transaction_rollback);
	
	AMX_DECLARE_NATIVE(mysql_stat);
	AMX_DECLARE_NATIVE(mysql_set_charset);
	AMX_DECLARE_NATIVE(mysql_get_charset);
	

	//Cache natives
	AMX_DECLARE_NATIVE(cache_get_data);
	AMX_DECLARE_NATIVE(cache_get_row_count);
	AMX_DECLARE_NATIVE(cache_get_field_count);
	AMX_DECLARE_NATIVE(cache_get_field_name);

	AMX_DECLARE_NATIVE(cache_get_row);
	AMX_DECLARE_NATIVE(cache_get_row_int);
	AMX_DECLARE_NATIVE(cache_get_row_float);
	AMX_DECLARE_NATIVE(cache_get_row_bool);

	AMX_DECLARE_NATIVE(cache_get_field_content);
	AMX_DECLARE_NATIVE(cache_get_field_content_int);
	AMX_DECLARE_NATIVE(cache_get_field_content_float);
	AMX_DECLARE_NATIVE(cache_get_field_content_bool);

	AMX_DECLARE_NATIVE(cache_save);
	AMX_DECLARE_NATIVE(cache_delete);
	AMX_DECLARE_NATIVE(cache_set_active);
	AMX_DECLARE_NATIVE(cache_is_valid);
	
	AMX_DECLARE_NATIVE(cache_affected_rows);
	AMX_DECLARE_NATIVE(cache_insert_id);
	AMX_DECLARE_NATIVE(cache_warning_count);

	AMX_DECLARE_NATIVE(cache_get_query_exec_time);
	AMX_DECLARE_NATIVE(cache_get_query_string);

	AMX_DECLARE_NATIVE(cache_get_value_index);
	AMX_DECLARE_NATIVE(cache_get_value_index_int);
	AMX_DECLARE_NATIVE(cache_get_value_index_float);
	AMX_DECLARE_NATIVE(cache_is_value_index_null);
	AMX_DECLARE_NATIVE(cache_get_value_name);
	AMX_DECLARE_NATIVE(cache_get_value_name_int);
	AMX_DECLARE_NATIVE(cache_get_value_name_float);
	AMX_DECLARE_NATIVE(cache_is_value_name_null);
	AMX_DECLARE_NATIVE(cache_get_field_type);
	AMX_DECLARE_NATIVE(cache_get_result_count);
	AMX_DECLARE_NATIVE(cache_set_result);
	AMX_DECLARE_NATIVE(cache_unset_active);
	AMX_DECLARE_NATIVE(cache_is_any_active);
};


#endif // INC_CSCRIPTING_H
