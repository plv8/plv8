/*-------------------------------------------------------------------------
 *
 * plv8_type.cc : Postgres from/to v8 data converters.
 *
 * Copyright (c) 2009-2012, the PLV8JS Development Group.
 *-------------------------------------------------------------------------
 */
#include "plv8.h"

extern "C" {
#if JSONB_DIRECT_CONVERSION
#include <time.h>
#endif
#include "access/htup_details.h"
#include "catalog/pg_type.h"
#include "parser/parse_coerce.h"
#include "utils/array.h"
#include "utils/date.h"
#include "utils/datetime.h"
#include "utils/builtins.h"
#include "utils/jsonb.h"
#include "utils/lsyscache.h"
#include "utils/syscache.h"
#include "utils/typcache.h"
#include "nodes/memnodes.h"
#include "utils/memutils.h"
#include "fmgr.h"
} // extern "C"

#ifdef DatumGetNumeric
#undef DatumGetNumeric
static inline ::Numeric
DatumGetNumeric(Datum X)
{
	return (::Numeric) PG_DETOAST_DATUM(X);
}
#endif

using namespace v8;

static Datum ToScalarDatum(Handle<v8::Value> value, bool *isnull, plv8_type *type);
static Datum ToArrayDatum(Handle<v8::Value> value, bool *isnull, plv8_type *type);
static Local<v8::Value> ToScalarValue(Datum datum, bool isnull, plv8_type *type);
static Local<v8::Value> ToArrayValue(Datum datum, bool isnull, plv8_type *type);
static Local<v8::Value> ToRecordValue(Datum datum, bool isnull, plv8_type *type);
static double TimestampTzToEpoch(TimestampTz tm);
static Datum EpochToTimestampTz(double epoch);
static double DateToEpoch(DateADT date);
static Datum EpochToDate(double epoch);

void
plv8_fill_type(plv8_type *type, Oid typid, MemoryContext mcxt)
{
	bool    ispreferred;

	if (!mcxt)
		mcxt = CurrentMemoryContext;

	type->typid = typid;
	type->fn_input.fn_mcxt = type->fn_output.fn_mcxt = mcxt;
	get_type_category_preferred(typid, &type->category, &ispreferred);
	type->is_composite = (type->category == TYPCATEGORY_COMPOSITE);
	get_typlenbyvalalign(typid, &type->len, &type->byval, &type->align);

	if (get_typtype(typid) == TYPTYPE_DOMAIN)
	{
		HeapTuple	tp;
		Form_pg_type typtup;

		tp = SearchSysCache1(TYPEOID, ObjectIdGetDatum(typid));

		if (HeapTupleIsValid(tp))
		{
			/*
			 * Check if the type is the external array types.
			 */
			typtup = (Form_pg_type) GETSTRUCT(tp);
			if (strcmp(NameStr(typtup->typname),
						"plv8_int2array") == 0)
			{
				type->ext_array = kExternalShortArray;
			}
			else if (strcmp(NameStr(typtup->typname),
						"plv8_int4array") == 0)
			{
				type->ext_array = kExternalIntArray;
			}
			else if (strcmp(NameStr(typtup->typname),
						"plv8_float4array") == 0)
			{
				type->ext_array = kExternalFloatArray;
			}
			else if (strcmp(NameStr(typtup->typname),
						"plv8_float8array") == 0)
			{
				type->ext_array = kExternalDoubleArray;
			}
			else if (strcmp(NameStr(typtup->typname),
						"plv8_int8array") == 0)
			{
				type->ext_array = kExternalInt64Array;
			}

			ReleaseSysCache(tp);
		}
		else
			elog(ERROR, "cache lookup failed for type %d", typid);

		if (type->ext_array)
			return;

		/* If not, do as usual. */
	}

	if (type->category == TYPCATEGORY_ARRAY)
	{
		Oid      elemid = get_element_type(typid);

		if (elemid == InvalidOid)
			ereport(ERROR,
				(errmsg("cannot determine element type of array: %u", typid)));

		type->typid = elemid;
		type->is_composite = (TypeCategory(elemid) == TYPCATEGORY_COMPOSITE);
		get_typlenbyvalalign(type->typid, &type->len, &type->byval, &type->align);
	}

	if (type->category == TYPCATEGORY_PSEUDOTYPE)
	{
    type->is_composite = true;
	}
}

/*
 * Return the database type inferred by the JS value type.
 * If none looks appropriate, InvalidOid is returned (currently,
 * objects and arrays are in this case).
 */
Oid
inferred_datum_type(Handle<v8::Value> value)
{
	if (value->IsUndefined() || value->IsNull())
		return TEXTOID;
	if (value->IsBoolean())
		return BOOLOID;
	else if (value->IsInt32())
		return INT4OID;
	else if (value->IsUint32())
		return INT8OID;
	else if (value->IsBigInt())
		return INT8OID;
	else if (value->IsNumber())
		return FLOAT8OID;
	else if (value->IsString())
		return TEXTOID;
	else if (value->IsDate())
		return TIMESTAMPOID;
/*
	else if (value->IsObject())
	else if (value->IsArray())
*/

	return InvalidOid;
}

static Local<v8::Value>
EnsureStringForCString(Isolate *isolate, Local<v8::Value> value)
{
	if (value.IsEmpty())
		return v8::String::Empty(isolate);
	if (value->IsString())
		return value;
	Local<Context> context = isolate->GetCurrentContext();
	TryCatch try_catch(isolate);
	Local<v8::String> str;
	if (!value->ToString(context).ToLocal(&str))
	{
		if (try_catch.HasCaught())
			throw js_error(try_catch);
		throw js_error("failed to convert value to string");
	}
	return str;
}

#if JSONB_DIRECT_CONVERSION

static Local<v8::Value>
GetJsonbValue(JsonbValue *scalarVal) {
  Isolate *isolate = Isolate::GetCurrent();

  if (scalarVal->type == jbvNull) {
		return Local<v8::Value>::New(isolate, Null(isolate));
  } else if (scalarVal->type == jbvString) {
    /* The string is length-delimited; pass the length rather than copying it to the stack. */
		return Local<v8::Value>::New(isolate, v8::String::NewFromUtf8(isolate, scalarVal->val.string.val, v8::NewStringType::kNormal, scalarVal->val.string.len).ToLocalChecked());
  } else if (scalarVal->type == jbvNumeric) {
		return Local<v8::Value>::New(isolate, Number::New(isolate, DatumGetFloat8(DirectFunctionCall1(numeric_float8, PointerGetDatum(scalarVal->val.numeric)))));
  } else if (scalarVal->type == jbvBool) {
		return Local<v8::Value>::New(isolate, v8::Boolean::New(isolate, scalarVal->val.boolean));
  } else {
    elog(ERROR, "unknown jsonb scalar type");
    return Local<v8::Value>::New(isolate, Null(isolate));
  }
}

static Local<v8::Object>
JsonbIterate(JsonbIterator **it, Local<v8::Object> container) {
  Isolate *isolate = Isolate::GetCurrent();
	Local<Context>		context = isolate->GetCurrentContext();
  JsonbValue val;
	int32 count = 0;
  JsonbIteratorToken token;
	Local<v8::Value> key;
	Local<v8::Object> obj;

  token = JsonbIteratorNext(it, &val, false);
  while (token != WJB_DONE) {
    switch (token) {
    case WJB_BEGIN_OBJECT:
			obj = v8::Object::New(isolate);
			if (container->IsArray()) {
				container->CreateDataProperty(context, count, JsonbIterate(it, obj)).Check();
				count++;
			} else {
				container->CreateDataProperty(context, key.As<v8::Name>(), JsonbIterate(it, obj)).Check();
			}
      break;

    case WJB_END_OBJECT:
      return container;

      break;

    case WJB_BEGIN_ARRAY:
			obj = v8::Array::New(isolate);
			if (container->IsArray()) {
				container->CreateDataProperty(context, count, JsonbIterate(it, obj)).Check();
				count++;
			} else {
				container->CreateDataProperty(context, key.As<v8::Name>(), JsonbIterate(it, obj)).Check();
			}
      break;

    case WJB_END_ARRAY:
      return container;

      break;

    case WJB_KEY:
			key = GetJsonbValue(&val);

      break;

    case WJB_VALUE:
      // object value
			container->CreateDataProperty(context, key.As<v8::Name>(), GetJsonbValue(&val)).Check();
      break;

    case WJB_ELEM:
      // array element
			container->CreateDataProperty(context, count, GetJsonbValue(&val)).Check();
			count++;
      break;

    case WJB_DONE:
      return container;
      break;

    default:
      elog(ERROR, "unknown jsonb iterator value");
    }

    token = JsonbIteratorNext(it, &val, false);
  }

  return container;
}

static Local<Object>
ConvertJsonb(JsonbContainer *in) {
	Isolate *isolate = Isolate::GetCurrent();
	JsonbValue val;
	JsonbIterator *it = JsonbIteratorInit(in);
	JsonbIteratorToken token = JsonbIteratorNext(&it, &val, false);

	Local<Object> container;

	if (token == WJB_BEGIN_ARRAY) {
		container = v8::Array::New(isolate);
	} else {
		container = v8::Object::New(isolate);
	}

	return JsonbIterate(&it, container);
}

#define PLV8_MAX_JSONB_DEPTH 100

#if PG_VERSION_NUM >= 190000
static JsonbValue *
JsonbObjectFromObject(JsonbInState *pstate, Local<v8::Object> object, int depth = 0);
static JsonbValue *
JsonbArrayFromArray(JsonbInState *pstate, Local<v8::Object> object, int depth = 0);
#else
static JsonbValue *
JsonbObjectFromObject(JsonbParseState **pstate, Local<v8::Object> object, int depth = 0);
static JsonbValue *
JsonbArrayFromArray(JsonbParseState **pstate, Local<v8::Object> object, int depth = 0);
#endif

static void LogType(Local<v8::Value> val, bool asError = true) {
	if( val->IsUndefined() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Undefined");
	if( val->IsNull() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Null");
	if( val->IsTrue() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: True");
	if( val->IsFalse() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: False");
	if( val->IsName() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Name");
	if( val->IsString() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: String");
	if( val->IsSymbol() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Symbol");
	if( val->IsFunction() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Function");
	if( val->IsArray() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Array");
	if( val->IsObject() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Object");
	if( val->IsBoolean() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Boolean");
	if( val->IsNumber() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Number");
	if( val->IsExternal() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: External");
	if( val->IsInt32() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Int32");
	if( val->IsUint32() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Uint32");
	if( val->IsDate() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Date");
	if( val->IsArgumentsObject() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Arguments Object");
	if( val->IsBooleanObject() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Boolean Object");
	if( val->IsNumberObject() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Number Object");
	if( val->IsStringObject() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: String Object");
	if( val->IsSymbolObject() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Symbol Object");
	if( val->IsNativeError() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Native Error");
	if( val->IsRegExp() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: RegExp");
	if( val->IsGeneratorFunction() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Generator Function");
	if( val->IsGeneratorObject() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Generator Object");
	if( val->IsPromise() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Promise");
	if( val->IsMap() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Map");
	if( val->IsSet() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Set");
	if( val->IsMapIterator() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Map Iterator");
	if( val->IsSetIterator() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Set Iterator");
	if( val->IsWeakMap() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Weak Map");
	if( val->IsWeakSet() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Weak Set");
	if( val->IsArrayBuffer() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Array Buffer");
	if( val->IsArrayBufferView() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Array Buffer View");
	if( val->IsTypedArray() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Typed Array");
	if( val->IsUint8Array() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Uint8 Array");
	if( val->IsUint8ClampedArray() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Uint8 Clamped Array");
	if( val->IsInt8Array() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Int8 Array");
	if( val->IsUint16Array() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Uint16 Array");
	if( val->IsInt16Array() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Int16 Array");
	if( val->IsUint32Array() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Uint32 Array");
	if( val->IsInt32Array() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Int32 Array");
	if( val->IsFloat32Array() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Float32 Array");
	if( val->IsFloat64Array() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Float64 Array");
	if( val->IsDataView() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Data View");
	if( val->IsSharedArrayBuffer() )
	  elog((asError ? ERROR : NOTICE), "Unaccounted for type: Shared Buffer Array");
}

/*
 * Format epoch milliseconds like JavaScript's Date.prototype.toISOString():
 * YYYY-MM-DDTHH:MM:SS.sssZ, or +/-YYYYYY-... outside of years 0000-9999.
 * Handles dates before 1970 and the full +/-8.64e15 ms range, which
 * gmtime()/strftime() cannot do safely.  The result is NUL terminated and
 * palloc'd; use strlen() for its length.
 */
static char *
TimeAs8601 (double millis) {
	char *buf = (char *)palloc(40);

	int64 total = (int64) floor(millis);
	int64 days = total / 86400000;
	int64 msofday = total % 86400000;
	if (msofday < 0) {
		msofday += 86400000;
		days--;
	}

	/* civil-from-days, proleptic Gregorian calendar */
	int64 z = days + 719468;
	int64 era = (z >= 0 ? z : z - 146096) / 146097;
	int64 doe = z - era * 146097;
	int64 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	int64 year = yoe + era * 400;
	int64 doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	int64 mp = (5 * doy + 2) / 153;
	int day = (int) (doy - (153 * mp + 2) / 5 + 1);
	int month = (int) (mp < 10 ? mp + 3 : mp - 9);
	if (month <= 2) {
		year++;
	}

	int hour = (int) (msofday / 3600000);
	int minute = (int) ((msofday / 60000) % 60);
	int second = (int) ((msofday / 1000) % 60);
	int ms = (int) (msofday % 1000);

	if (year >= 0 && year <= 9999) {
		snprintf(buf, 40, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
				 (int) year, month, day, hour, minute, second, ms);
	} else {
		snprintf(buf, 40, "%c%06d-%02d-%02dT%02d:%02d:%02d.%03dZ",
				 year < 0 ? '-' : '+', (int) (year < 0 ? -year : year),
				 month, day, hour, minute, second, ms);
	}

	return buf;
}

static JsonbValue *
#if PG_VERSION_NUM >= 190000
JsonbFromValue(JsonbInState *pstate, Local<v8::Value> value, JsonbIteratorToken type) {
#else
JsonbFromValue(JsonbParseState **pstate, Local<v8::Value> value, JsonbIteratorToken type) {
#endif
	Isolate *isolate = Isolate::GetCurrent();
	Local<Context>		context = isolate->GetCurrentContext();
	JsonbValue val;

	// if the token type is a key, the only valid value is jbvString
	if (type == WJB_KEY) {
		val.type = jbvString;
		v8::String::Utf8Value utf8(isolate, EnsureStringForCString(isolate, value));
		val.val.string.val = ToCStringCopy(utf8);
		val.val.string.len = utf8.length();
	} else {
		if (value->IsBoolean()) {
			val.type = jbvBool;
			val.val.boolean = value->BooleanValue(isolate);
		} else if (value->IsNull()) {
			val.type = jbvNull;
		} else if (value->IsUndefined()) {
			return NULL;
		} else if (value->IsString()) {
			val.type = jbvString;
			v8::String::Utf8Value utf8(isolate, EnsureStringForCString(isolate, value));
			val.val.string.val = ToCStringCopy(utf8);
			val.val.string.len = utf8.length();
		} else if (value->IsNumber()) {
			if (value->IsInt32()) {
				int32 iv = Plv8ToInt32(isolate, context, value);
				val.val.numeric = DatumGetNumeric(DirectFunctionCall1(int4_numeric, Int32GetDatum(iv)));
				val.type = jbvNumeric;
			} else if (value->IsUint32()) {
				int64 iv = (int64) Plv8ToUint32(isolate, context, value);
				val.val.numeric = DatumGetNumeric(DirectFunctionCall1(int8_numeric, Int64GetDatum(iv)));
				val.type = jbvNumeric;
			} else {
				float8 fv = (float8) Plv8ToNumber(isolate, context, value);

				val.val.numeric = DatumGetNumeric(DirectFunctionCall1(float8_numeric, Float8GetDatum(fv)));
				val.type = jbvNumeric;
			}
		} else if (value->IsDate()) {
			double t = Plv8ToNumber(isolate, context, value);
			if (isnan(t)) {
				val.type = jbvNull;
			} else {
				val.val.string.val = TimeAs8601(t);
				val.val.string.len = strlen(val.val.string.val);
				val.type = jbvString;
			}
		} else {
			LogType(value, false);
			val.type = jbvString;
			v8::String::Utf8Value utf8(isolate, EnsureStringForCString(isolate, value));
			val.val.string.val = ToCStringCopy(utf8);
			val.val.string.len = utf8.length();
		}
	}

#if PG_VERSION_NUM >= 190000
	pushJsonbValue(pstate, type, &val);
	return pstate->result;
#else
	return pushJsonbValue(pstate, type, &val);
#endif
}

static JsonbValue *
#if PG_VERSION_NUM >= 190000
JsonbArrayFromArray(JsonbInState *pstate, Local<v8::Object> object, int depth) {
#else
JsonbArrayFromArray(JsonbParseState **pstate, Local<v8::Object> object, int depth) {
#endif
	if (depth > PLV8_MAX_JSONB_DEPTH)
		throw js_error("stack depth limit exceeded");

	Isolate *isolate = Isolate::GetCurrent();
	Local<Context>		context = isolate->GetCurrentContext();
#if PG_VERSION_NUM >= 190000
	pushJsonbValue(pstate, WJB_BEGIN_ARRAY, NULL);
	JsonbValue *val = pstate->result;
#else
	JsonbValue *val = pushJsonbValue(pstate, WJB_BEGIN_ARRAY, NULL);
#endif
	Local<v8::Array> a = Local<v8::Array>::Cast(object);
	for (size_t i = 0; i < a->Length(); i++) {
		Local<v8::Value> o = Plv8GetElement(isolate, context, a, i);

		if (o->IsArray()) {
			val = JsonbArrayFromArray(pstate, Local<v8::Array>::Cast(o), depth + 1);
		} else if (o->IsObject()) {
			val = JsonbObjectFromObject(pstate, Local<v8::Object>::Cast(o), depth + 1);
		} else {
			val = JsonbFromValue(pstate, o, WJB_ELEM);
		}
	}

#if PG_VERSION_NUM >= 190000
	pushJsonbValue(pstate, WJB_END_ARRAY, NULL);
	val = pstate->result;
#else
	val = pushJsonbValue(pstate, WJB_END_ARRAY, NULL);
#endif

	return val;
}

static JsonbValue *
#if PG_VERSION_NUM >= 190000
JsonbObjectFromObject(JsonbInState *pstate, Local<v8::Object> object, int depth) {
#else
JsonbObjectFromObject(JsonbParseState **pstate, Local<v8::Object> object, int depth) {
#endif
	if (depth > PLV8_MAX_JSONB_DEPTH)
		throw js_error("stack depth limit exceeded");

	Isolate *isolate = Isolate::GetCurrent();
	Local<Context>		context = isolate->GetCurrentContext();
#if PG_VERSION_NUM >= 190000
	pushJsonbValue(pstate, WJB_BEGIN_OBJECT, NULL);
	JsonbValue *val = pstate->result;
#else
	JsonbValue *val = pushJsonbValue(pstate, WJB_BEGIN_OBJECT, NULL);
#endif
	TryCatch try_catch(isolate);
	Local<Array> arr;
	if (!object->GetOwnPropertyNames(context).ToLocal(&arr))
	{
		if (try_catch.HasCaught())
			throw js_error(try_catch);
		throw js_error("failed to get own property names");
	}

	/*
	 * Rows produced by SPI in preserve_numeric_precision mode carry a hidden
	 * __numeric_columns list; string values in those columns are exact numeric
	 * text and are emitted as jsonb numbers rather than strings.
	 */
	Local<Array> numeric_cols;
	{
		Local<v8::String> tag = ToString("__numeric_columns");
		Local<v8::Value> tagval;
		if (object->HasOwnProperty(context, tag).FromMaybe(false) &&
			object->Get(context, tag).ToLocal(&tagval) && tagval->IsArray())
			numeric_cols = Local<Array>::Cast(tagval);
	}

	for (size_t i = 0; i < arr->Length(); i++) {
		Local<v8::Value> v = Plv8GetElement(isolate, context, arr, i);
		val = JsonbFromValue(pstate, v, WJB_KEY);
		Local<v8::Value> o = Plv8GetProperty(isolate, context, object, v);

		if (!numeric_cols.IsEmpty() && o->IsString())
		{
			bool is_numeric_col = false;
			for (uint32_t n = 0; n < numeric_cols->Length() && !is_numeric_col; n++)
			{
				Local<v8::Value> cn;
				if (numeric_cols->Get(context, n).ToLocal(&cn) && cn->StrictEquals(v))
					is_numeric_col = true;
			}
			if (is_numeric_col)
			{
				v8::String::Utf8Value utf8(isolate, o);
				const char *s = *utf8;
				bool plain = (s != NULL && *s != '\0');
				int ndots = 0;
				for (const char *p = s; plain && *p; p++)
				{
					if (*p == '-' && p == s) continue;
					if (*p == '.') { if (++ndots > 1) plain = false; continue; }
					if (*p < '0' || *p > '9') plain = false;
				}
				if (plain)
				{
					JsonbValue nv;
					nv.type = jbvNumeric;
					nv.val.numeric = DatumGetNumeric(DirectFunctionCall3(numeric_in, CStringGetDatum(s),
																		  ObjectIdGetDatum(InvalidOid), Int32GetDatum(-1)));
#if PG_VERSION_NUM >= 190000
					pushJsonbValue(pstate, WJB_VALUE, &nv);
					val = pstate->result;
#else
					val = pushJsonbValue(pstate, WJB_VALUE, &nv);
#endif
					continue;
				}
			}
		}

		if (o->IsDate()) {
			val = JsonbFromValue(pstate, o, WJB_VALUE);
		} else if (o->IsArray()) {
			val = JsonbArrayFromArray(pstate, Local<v8::Array>::Cast(o), depth + 1);
		} else if (o->IsObject()) {
			val = JsonbObjectFromObject(pstate, Local<v8::Object>::Cast(o), depth + 1);
		} else {
			val = JsonbFromValue(pstate, o, WJB_VALUE);
		}
	}
#if PG_VERSION_NUM >= 190000
	pushJsonbValue(pstate, WJB_END_OBJECT, NULL);
	val = pstate->result;
#else
	val = pushJsonbValue(pstate, WJB_END_OBJECT, NULL);
#endif
	return val;
}

static Jsonb *
ConvertObject(Local<v8::Object> object) {
	// create a new memory context for conversion
	MemoryContext oldcontext = CurrentMemoryContext;
	MemoryContext conversion_context;

	conversion_context = AllocSetContextCreate(CurrentMemoryContext,
						"JSONB Conversion Context",
						ALLOCSET_SMALL_SIZES);

	MemoryContextSwitchTo(conversion_context);

#if PG_VERSION_NUM >= 190000
	JsonbInState pstate = {0};
#else
	JsonbParseState *pstate = NULL;
#endif
	JsonbValue *val = NULL;

	try
	{
		if (object.IsEmpty())
			throw js_error("cannot convert empty value to jsonb");

		if (object->IsArray()) {
			val = JsonbArrayFromArray(&pstate, object, 0);
		} else if (object->IsObject()) {
			val = JsonbObjectFromObject(&pstate, object, 0);
		} else {
			pushJsonbValue(&pstate, WJB_BEGIN_ARRAY, NULL);
			JsonbFromValue(&pstate, object, WJB_ELEM);
#if PG_VERSION_NUM >= 190000
			pushJsonbValue(&pstate, WJB_END_ARRAY, NULL);
			val = pstate.result;
#else
			val = pushJsonbValue(&pstate, WJB_END_ARRAY, NULL);
#endif
			val->val.array.rawScalar = true;
		}
	}
	catch (...)
	{
		MemoryContextSwitchTo(oldcontext);
		MemoryContextDelete(conversion_context);
		throw;
	}

	MemoryContextSwitchTo(oldcontext);

	Jsonb *ret = JsonbValueToJsonb(val);
	MemoryContextDelete(conversion_context);
	return ret;
}
#endif

static Local<Object>
CreateExternalArray(void *data, plv8_external_array_type array_type,
					int byte_size)
{
	Isolate* isolate = Isolate::GetCurrent();
	Local<v8::ArrayBuffer> buffer;
	Local<v8::TypedArray> array;

	if (byte_size < 0)
		throw js_error("negative external array byte size");

	if (byte_size > 0 && data != NULL)
	{
		std::unique_ptr<v8::BackingStore> store =
			v8::ArrayBuffer::NewBackingStore(
				isolate,
				static_cast<size_t>(byte_size),
				v8::BackingStoreInitializationMode::kUninitialized,
				v8::BackingStoreOnFailureMode::kReturnNull);
		if (!store)
			throw js_error("Out of memory error");
		// needs to be a copy, as the data could go away
		memcpy(store->Data(), data, static_cast<size_t>(byte_size));
		buffer = v8::ArrayBuffer::New(isolate, std::move(store));
	}
	else
	{
		if (!v8::ArrayBuffer::MaybeNew(isolate, static_cast<size_t>(byte_size)).ToLocal(&buffer))
			throw js_error("Out of memory error");
	}

	switch (array_type)
	{
	case kExternalByteArray:
		array = v8::Int8Array::New(buffer, 0, byte_size);
		break;
	case kExternalUnsignedByteArray:
		array = v8::Uint8Array::New(buffer, 0, byte_size);
		break;
	case kExternalShortArray:
		array = v8::Int16Array::New(buffer, 0, byte_size / sizeof(int16));
		break;
	case kExternalUnsignedShortArray:
		array = v8::Uint16Array::New(buffer, 0, byte_size / sizeof(int16));
		break;
	case kExternalIntArray:
		array = v8::Int32Array::New(buffer, 0, byte_size / sizeof(int32));
		break;
	case kExternalUnsignedIntArray:
		array = v8::Uint32Array::New(buffer, 0, byte_size / sizeof(int32));
		break;
	case kExternalFloatArray:
		array = v8::Float32Array::New(buffer, 0, byte_size / sizeof(float4));
		break;
	case kExternalDoubleArray:
		array = v8::Float64Array::New(buffer, 0, byte_size / sizeof(float8));
		break;
	case kExternalInt64Array:
		array = v8::BigInt64Array::New(buffer, 0, byte_size / sizeof(int64));
		break;
	default:
		throw js_error("unexpected array type");
	}

	return array;
}

static void *
ExtractExternalArrayDatum(Handle<v8::Value> value, plv8_type *type)
{
	if (value.IsEmpty() || value->IsUndefined() || value->IsNull() || type == NULL) {
		return NULL;
	}

	if (value->IsTypedArray())
	{
		v8::Local<v8::TypedArray> array = v8::Local<v8::TypedArray>::Cast(value);
		void *data = array->Buffer()->GetBackingStore()->Data();
		size_t offset = array->ByteOffset();
		size_t len = array->ByteLength();

		if (type->typid == BYTEAOID && type->category != TYPCATEGORY_ARRAY)
		{
			size_t size = len + VARHDRSZ;
			void *result = palloc(size);
			SET_VARSIZE(result, size);
			if (len > 0 && data != NULL)
				memcpy(VARDATA(result), (const char *) data + offset, len);
			return result;
		}

		if (type->category == TYPCATEGORY_ARRAY)
		{
			Oid elemtype = InvalidOid;
			int16 elemsz = 0;

			if (value->IsInt16Array() || value->IsUint16Array())
			{
				elemtype = INT2OID;
				elemsz = sizeof(int16);
			}
			else if (value->IsInt32Array() || value->IsUint32Array())
			{
				elemtype = INT4OID;
				elemsz = sizeof(int32);
			}
			else if (value->IsFloat32Array())
			{
				elemtype = FLOAT4OID;
				elemsz = sizeof(float4);
			}
			else if (value->IsFloat64Array())
			{
				elemtype = FLOAT8OID;
				elemsz = sizeof(float8);
			}
			else if (value->IsBigInt64Array() || value->IsBigUint64Array())
			{
				elemtype = INT8OID;
				elemsz = sizeof(int64);
			}
			else if ((value->IsInt8Array() || value->IsUint8Array()) &&
					 (type->ext_array == kExternalByteArray ||
					  type->ext_array == kExternalUnsignedByteArray))
			{
				elemtype = type->typid;
				elemsz = 1;
			}
			else
			{
				return NULL;
			}

			Oid expected_elemtype = type->typid;
			switch (type->ext_array)
			{
			case kExternalShortArray:
			case kExternalUnsignedShortArray:
				expected_elemtype = INT2OID;
				break;
			case kExternalIntArray:
			case kExternalUnsignedIntArray:
				expected_elemtype = INT4OID;
				break;
			case kExternalFloatArray:
				expected_elemtype = FLOAT4OID;
				break;
			case kExternalDoubleArray:
				expected_elemtype = FLOAT8OID;
				break;
			case kExternalInt64Array:
				expected_elemtype = INT8OID;
				break;
			default:
				break;
			}

			if (elemtype != expected_elemtype || elemsz <= 0)
				return NULL;

			size_t size = len + ARR_OVERHEAD_NONULLS(1);
			ArrayType *result = (ArrayType *) palloc0(size);
			SET_VARSIZE(result, size);
			result->ndim = 1;
			result->dataoffset = 0;
			result->elemtype = elemtype;
			*ARR_DIMS(result) = (int) (len / elemsz);
			*ARR_LBOUND(result) = 1;
			if (len > 0 && data != NULL)
				memcpy(ARR_DATA_PTR(result), (const char *) data + offset, len);
			return result;
		}
	}

	return NULL;
}

Datum
ToDatum(Handle<v8::Value> value, bool *isnull, plv8_type *type)
{
	if (type->category == TYPCATEGORY_ARRAY)
		return ToArrayDatum(value, isnull, type);
	else
		return ToScalarDatum(value, isnull, type);
}

static Datum
ToScalarDatum(Handle<v8::Value> value, bool *isnull, plv8_type *type)
{
	Isolate* isolate = Isolate::GetCurrent();
	Local<Context> context = isolate->GetCurrentContext();
	if (type->category == TYPCATEGORY_COMPOSITE)
		return ToRecordDatum(value, isnull, type);

	if (value.IsEmpty() || value->IsUndefined() || value->IsNull())
	{
		*isnull = true;
		return (Datum) 0;
	}

	*isnull = false;
	switch (type->typid)
	{
	case OIDOID:
		if (value->IsNumber())
			return ObjectIdGetDatum(Plv8ToUint32(isolate, context, value));
		break;
	case BOOLOID:
		if (value->IsBoolean())
			return BoolGetDatum(value->BooleanValue(isolate));
		if (value->IsNumber())
			return BoolGetDatum(Plv8ToInt32(isolate, context, value) != 0);
		if (value->IsBigInt())
			return BoolGetDatum(BigInt::Cast(*value)->Int64Value() != 0);
		break;
	case INT2OID:
		if (value->IsNumber())
#ifdef CHECK_INTEGER_OVERFLOW
			return DirectFunctionCall1(int82,
					Int64GetDatum(Plv8ToInteger(isolate, context, value)));
#else
			return Int16GetDatum((int16) Plv8ToInt32(isolate, context, value));
#endif
		break;
	case INT4OID:
		if (value->IsNumber())
#ifdef CHECK_INTEGER_OVERFLOW
			return DirectFunctionCall1(int84,
					Int64GetDatum(Plv8ToInteger(isolate, context, value)));
#else
			return Int32GetDatum((int32) Plv8ToInt32(isolate, context, value));
#endif
		break;
	case INT8OID:
		if (value->IsBigInt()) {
			BigInt *b = BigInt::Cast(*value);
			return Int64GetDatum((int64) b->Int64Value());
		}
		if (value->IsNumber())
			return Int64GetDatum((int64) Plv8ToInteger(isolate, context, value));
		break;
	case FLOAT4OID:
		if (value->IsNumber())
			return Float4GetDatum((float4) Plv8ToNumber(isolate, context, value));
		break;
	case FLOAT8OID:
		if (value->IsNumber())
			return Float8GetDatum((float8) Plv8ToNumber(isolate, context, value));
		break;
	case NUMERICOID:
		if (value->IsBigInt()) {
			v8::String::Utf8Value utf8(isolate, EnsureStringForCString(isolate, value));
			return DirectFunctionCall3(numeric_in, (Datum) *utf8, ObjectIdGetDatum(InvalidOid), Int32GetDatum((int32) -1));
		}
		if (value->IsNumber())
			return DirectFunctionCall1(float8_numeric,
					Float8GetDatum((float8) Plv8ToNumber(isolate, context, value)));
		break;
	case DATEOID:
		if (value->IsDate())
			return EpochToDate(Plv8ToNumber(isolate, context, value));
		break;
	case TIMESTAMPOID:
	case TIMESTAMPTZOID:
		if (value->IsDate())
			return EpochToTimestampTz(Plv8ToNumber(isolate, context, value));
		break;
	case BYTEAOID:
		{
			if (value->IsArrayBufferView()) {
				/* any typed array or DataView: copy its bytes as they are */
				v8::Handle<v8::ArrayBufferView> view = v8::Handle<v8::ArrayBufferView>::Cast(value);
				size_t		len = view->ByteLength();
				size_t		size = len + VARHDRSZ;
				void	   *result = (void *) palloc(size);

				SET_VARSIZE(result, size);
				view->CopyContents(VARDATA(result), len);
				return PointerGetDatum(result);
			}

			if (value->IsArrayBuffer()) {
				v8::Handle<v8::ArrayBuffer> array = v8::Handle<v8::ArrayBuffer>::Cast(value);
				void *data = array->GetBackingStore()->Data();
				int		len = array->ByteLength();
				size_t		size = len + VARHDRSZ;
				void	   *result = (void *) palloc(size);

				SET_VARSIZE(result, size);
				memcpy(VARDATA(result), data, len);
				return PointerGetDatum(result);
			}

			void *datum_p = ExtractExternalArrayDatum(value, type);

			if (datum_p)
			{
				return PointerGetDatum(datum_p);
			}
		}
		break;

		case JSONBOID:
#if JSONB_DIRECT_CONVERSION
		{
			Jsonb *obj = ConvertObject(Local<v8::Object>::Cast(value));
			PG_RETURN_JSONB_P(DatumGetJsonbP((unsigned long)obj));
		}
#else // JSONB_DIRECT_CONVERSION
		if (value->IsObject() || value->IsArray())
		{
			JSONObject JSON;

			Handle<v8::Value> result = JSON.Stringify(value);
			CString str(result);

			return (Datum) DatumGetJsonbP(DirectFunctionCall1(jsonb_in, (Datum) (char *) str));
		}
#endif // JSONB_DIRECT_CONVERSION
		break;

	case JSONOID:
		if (value->IsObject() || value->IsArray())
		{
			JSONObject JSON;

			Handle<v8::Value> result = JSON.Stringify(value);
			CString str(result);

			return CStringGetTextDatum(str);
		}
		break;
	}

	/*
	 * Direct binary buffer return for pg_tle user-defined base types
	 * (stored internally as varlena / bytea with optional fixed length).
	 * Restricted strictly to superuser-owned functions/handlers with
	 * pass_user_types_as_bytes enabled and plv8.allow_raw_user_types = on.
	 */
	if (type->category == TYPCATEGORY_USER && !type->byval &&
		(value->IsUint8Array() || value->IsInt8Array() || value->IsArrayBuffer()))
	{
		if (!plv8_pass_user_types_as_bytes || !plv8_allow_raw_user_types)
		{
			PG_TRY();
			{
				ereport(ERROR,
						(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
						 errmsg("returning raw byte buffers for user-defined type %s requires superuser pass_user_types_as_bytes",
								format_type_be(type->typid))));
			}
			PG_CATCH();
			{
				throw pg_error();
			}
			PG_END_TRY();
		}

		const char *src_bytes = NULL;
		size_t byte_len = 0;

		if (value->IsUint8Array() || value->IsInt8Array())
		{
			v8::Handle<v8::Uint8Array> array = v8::Handle<v8::Uint8Array>::Cast(value);
			src_bytes = (const char *) array->Buffer()->GetBackingStore()->Data() + array->ByteOffset();
			byte_len = array->Length();
		}
		else if (value->IsArrayBuffer())
		{
			v8::Handle<v8::ArrayBuffer> ab = v8::Handle<v8::ArrayBuffer>::Cast(value);
			src_bytes = (const char *) ab->GetBackingStore()->Data();
			byte_len = ab->ByteLength();
		}

		if (byte_len > (size_t) MaxAllocSize - VARHDRSZ)
		{
			PG_TRY();
			{
				ereport(ERROR,
						(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
						 errmsg("returned buffer length %zu exceeds maximum varlena size",
								byte_len)));
			}
			PG_CATCH();
			{
				throw pg_error();
			}
			PG_END_TRY();
		}

		size_t varlena_size = byte_len + VARHDRSZ;
		if (type->len > 0 && (size_t) type->len != varlena_size)
		{
			PG_TRY();
			{
				ereport(ERROR,
						(errcode(ERRCODE_DATA_EXCEPTION),
						 errmsg("type %s is defined as fixed-size %d, but returned buffer has internal length %zu",
								format_type_be(type->typid), (int) type->len, varlena_size)));
			}
			PG_CATCH();
			{
				throw pg_error();
			}
			PG_END_TRY();
		}

		void *res_varlena = palloc(varlena_size);
		SET_VARSIZE(res_varlena, varlena_size);
		if (byte_len > 0 && src_bytes != NULL)
			memcpy(VARDATA(res_varlena), src_bytes, byte_len);
		return PointerGetDatum(res_varlena);
	}

	/* Use lexical cast for non-numeric types. */
	CString		str(value);
	Datum		result;

	PG_TRY();
	{
		if (type->fn_input.fn_addr == NULL)
		{
			Oid    input_func;

			getTypeInputInfo(type->typid, &input_func, &type->ioparam);
			fmgr_info_cxt(input_func, &type->fn_input, type->fn_input.fn_mcxt);
		}
		result = InputFunctionCall(&type->fn_input, str, type->ioparam, -1);
	}
	PG_CATCH();
	{
		throw pg_error();
	}
	PG_END_TRY();

	return result;
}

static Datum
ToArrayDatum(Handle<v8::Value> value, bool *isnull, plv8_type *type)
{
	int			length;
	Datum	   *values;
	bool	   *nulls;
	int			ndims[1];
	int			lbs[] = {1};
	ArrayType  *result;
	Isolate *isolate = Isolate::GetCurrent();
	Local<Context>		context = isolate->GetCurrentContext();

	if (value.IsEmpty() || value->IsUndefined() || value->IsNull())
	{
		*isnull = true;
		return (Datum) 0;
	}

	void *datum_p = ExtractExternalArrayDatum(value, type);
	if (datum_p)
	{
		*isnull = false;
		return PointerGetDatum(datum_p);
	}

	Handle<Array> array(Handle<Array>::Cast(value));
	if (array.IsEmpty() || !array->IsArray())
		throw js_error("value is not an Array");

	length = array->Length();
	values = (Datum *) palloc(sizeof(Datum) * length);
	nulls = (bool *) palloc(sizeof(bool) * length);
	ndims[0] = length;
	plv8_type elem_type = *type;
	if (!type->is_composite)
	{
		bool ispreferred;
		get_type_category_preferred(elem_type.typid, &elem_type.category, &ispreferred);
	}
	try
	{
		for (int i = 0; i < length; i++) {
			Local<v8::Value> elem = Plv8GetElement(isolate, context, array, i);
			if (type->is_composite)
			{
				values[i] = ToRecordDatum(elem, &nulls[i], type);
			} else {
				values[i] = ToScalarDatum(elem, &nulls[i], &elem_type);
			}
		}
		if (!type->is_composite)
		{
			type->fn_input = elem_type.fn_input;
			type->ioparam = elem_type.ioparam;
		}
	}
	catch (...)
	{
		pfree(values);
		pfree(nulls);
		throw;
	}

	result = construct_md_array(values, nulls, 1, ndims, lbs,
				type->typid, type->len, type->byval, type->align);
	pfree(values);
	pfree(nulls);

	*isnull = false;
	return PointerGetDatum(result);
}

Datum
ToRecordDatum(Handle<v8::Value> value, bool *isnull, plv8_type *type, TupleDesc tupdesc)
{
	Datum		result = 0;

	if (value->IsUndefined() || value->IsNull())
	{
		*isnull = true;
		return (Datum) 0;
	}
	
	bool cleanup_tupdesc = false;

	PG_TRY();
	{
    if (tupdesc == NULL)
    {
      tupdesc = lookup_rowtype_tupdesc(type->typid, -1);
      cleanup_tupdesc = true;
    }
	}
	PG_CATCH();
	{
		throw pg_error();
	}
	PG_END_TRY();

	Converter	conv(tupdesc);

	try
	{
		result = conv.ToDatum(value);
	}
	catch (...)
	{
		if (cleanup_tupdesc)
			ReleaseTupleDesc(tupdesc);
		throw;
	}

	if (cleanup_tupdesc)
	  ReleaseTupleDesc(tupdesc);

	*isnull = false;
	return result;
}

Local<v8::Value>
ToValue(Datum datum, bool isnull, plv8_type *type)
{
	Isolate* isolate = Isolate::GetCurrent();
	if (isnull)
		return Local<v8::Value>::New(isolate, Null(isolate));
	else if (type->category == TYPCATEGORY_ARRAY || type->typid == RECORDARRAYOID)
		return ToArrayValue(datum, isnull, type);
	else if (type->category == TYPCATEGORY_COMPOSITE || type->typid == RECORDOID)
		return ToRecordValue(datum, isnull, type);
	else
		return ToScalarValue(datum, isnull, type);
}

static Local<v8::Value>
ToScalarValue(Datum datum, bool isnull, plv8_type *type)
{
	Isolate* isolate = Isolate::GetCurrent();
	switch (type->typid)
	{
	case OIDOID:
		return Uint32::New(isolate, DatumGetObjectId(datum));
	case BOOLOID:
		return v8::Boolean::New(isolate, DatumGetBool(datum));
	case INT2OID:
		return Int32::New(isolate, DatumGetInt16(datum));
	case INT4OID:
		return Int32::New(isolate, DatumGetInt32(datum));
	case INT8OID: {
#if BIGINT_GRACEFUL
		int64 v = DatumGetInt64(datum);

		if (v > INT32_MAX || v < INT32_MIN)
			return BigInt::New(isolate, v);
		return Number::New(isolate, v);
#else
		return BigInt::New(isolate, DatumGetInt64(datum));
#endif
	}
	case FLOAT4OID:
		return Number::New(isolate, DatumGetFloat4(datum));
	case FLOAT8OID:
		return Number::New(isolate, DatumGetFloat8(datum));
	case NUMERICOID:
	{
		float8	f = DatumGetFloat8(DirectFunctionCall1(numeric_float8, datum));

		/*
		 * With preserve_numeric_precision a numeric that cannot round-trip
		 * through a double (more than ~15 significant digits) is handed to
		 * JS as its exact text; otherwise it stays a Number.
		 */
		if (plv8_preserve_numeric_precision && !isnan(f) && !isinf(f))
		{
			Datum	back = DirectFunctionCall1(float8_numeric, Float8GetDatum(f));

			if (!DatumGetBool(DirectFunctionCall2(numeric_eq, datum, back)))
			{
				char   *str = DatumGetCString(DirectFunctionCall1(numeric_out, datum));
				Local<v8::String> result = ToString(str);

				pfree(str);
				return result;
			}
		}
		return Number::New(isolate, f);
	}
	case DATEOID:
		return Date::New(isolate->GetCurrentContext(), DateToEpoch(DatumGetDateADT(datum))).ToLocalChecked();
	case TIMESTAMPOID:
	case TIMESTAMPTZOID:
		return Date::New(isolate->GetCurrentContext(), TimestampTzToEpoch(DatumGetTimestampTz(datum))).ToLocalChecked();
	case TEXTOID:
	case VARCHAROID:
	case BPCHAROID:
	case XMLOID:
	{
		void	   *p = PG_DETOAST_DATUM_PACKED(datum);
		const char *str = VARDATA_ANY(p);
		int			len = VARSIZE_ANY_EXHDR(p);

		Local<v8::String>	result = ToString(str, len);

		if (p != DatumGetPointer(datum))
			pfree(p);	// free if detoasted
		return result;
	}
	case BYTEAOID:
	{
		void	   *p = PG_DETOAST_DATUM_PACKED(datum);
		Local<Object> result;
		try
		{
			result = CreateExternalArray(VARDATA_ANY(p),
										 kExternalUnsignedByteArray,
										 VARSIZE_ANY_EXHDR(p));
		}
		catch (...)
		{
			if (p != DatumGetPointer(datum))
				pfree(p);
			throw;
		}
		if (p != DatumGetPointer(datum))
			pfree(p);
		return result;
	}
	case JSONOID:
	{
		void	   *p = PG_DETOAST_DATUM_PACKED(datum);
		const char *str = VARDATA_ANY(p);
		int			len = VARSIZE_ANY_EXHDR(p);

		Local<v8::Value>	jsonString = ToString(str, len);
		JSONObject JSON;
		Local<v8::Value> result = Local<v8::Value>::New(isolate, JSON.Parse(jsonString));

		if (p != DatumGetPointer(datum))
			pfree(p);	// free if detoasted
		return result;
	}

	case JSONBOID:
	{
#if JSONB_DIRECT_CONVERSION
		Jsonb *jsonb = (Jsonb *) PG_DETOAST_DATUM(datum);
		Local<v8::Value> result;
		if (JB_ROOT_IS_SCALAR(jsonb)) {
			JsonbValue  jb;
			JsonbExtractScalar(&jsonb->root, &jb);
			result = GetJsonbValue(&jb);
		} else {
			result = ConvertJsonb(&jsonb->root);
		}
#else
		Local<v8::Value>	jsonString = ToString(datum, type);
		JSONObject JSON;
		Local<v8::Value> result = Local<v8::Value>::New(isolate, JSON.Parse(jsonString));
#endif

		return result;
	}

	default:
		/*
		 * Direct binary buffer argument passing for pg_tle user-defined base
		 * types (TYPCATEGORY_USER, stored internally as varlena / bytea) when
		 * invoking superuser-authorized pl/<any> (such as pl/v8-wasm) functions.
		 */
		if (plv8_pass_user_types_as_bytes && plv8_allow_raw_user_types &&
			type->category == TYPCATEGORY_USER && !type->byval)
		{
			if (type->len == -1)
			{
				void *p = PG_DETOAST_DATUM_PACKED(datum);
				Local<Object> result;
				try
				{
					result = CreateExternalArray(VARDATA_ANY(p),
												 kExternalUnsignedByteArray,
												 VARSIZE_ANY_EXHDR(p));
				}
				catch (...)
				{
					if (p != DatumGetPointer(datum))
						pfree(p);
					throw;
				}
				if (p != DatumGetPointer(datum))
					pfree(p);
				return result;
			}
			else if (type->len > (int16) VARHDRSZ)
			{
				const char *raw = (const char *) DatumGetPointer(datum);
				if (raw != NULL && !VARATT_IS_EXTENDED(raw) &&
					VARSIZE(raw) == (size_t) type->len)
				{
					return CreateExternalArray((void *) VARDATA(raw),
											   kExternalUnsignedByteArray,
											   (size_t) type->len - VARHDRSZ);
				}
			}
		}
		return ToString(datum, type);
	}
}

static Local<v8::Value>
ToArrayValue(Datum datum, bool isnull, plv8_type *type)
{
	Datum	   *values;
	bool	   *nulls;
	int			nelems;
	Isolate *isolate = Isolate::GetCurrent();
	Local<Context>		context = isolate->GetCurrentContext();

	/*
	 * If we can use an external array, do it instead.
	 */
	if (type->ext_array)
	{
		ArrayType   *array = DatumGetArrayTypePCopy(datum);

		/*
		 * We allow only non-NULL, 1-dim array.
		 */
		if (!ARR_HASNULL(array) && ARR_NDIM(array) <= 1)
		{
			if (ARR_ELEMTYPE(array)==INT2OID || ARR_ELEMTYPE(array)==INT4OID ||
          		   ARR_ELEMTYPE(array)==INT8OID || ARR_ELEMTYPE(array)==FLOAT4OID ||
          		   ARR_ELEMTYPE(array)==FLOAT8OID) 
			{
				int			data_bytes = ARR_SIZE(array) -
										ARR_OVERHEAD_NONULLS(1);
				Local<Object> ext_arr;
				try
				{
					ext_arr = CreateExternalArray(ARR_DATA_PTR(array),
												  type->ext_array,
												  data_bytes);
				}
				catch (...)
				{
					pfree(array);
					throw;
				}
				pfree(array);
				return ext_arr;
			}
		}

		pfree(array);
		throw js_error("NULL element, or multi-dimension array not allowed"
						" in external array type");
	}

	deconstruct_array(DatumGetArrayTypeP(datum),
						type->typid, type->len, type->byval, type->align,
						&values, &nulls, &nelems);
	Local<Array>  result = Array::New(isolate, nelems);
	plv8_type base = { 0 };
	bool    ispreferred;

	base.typid = type->typid;
	if (base.typid == RECORDARRAYOID)
		base.typid = RECORDOID;

	base.fn_input.fn_mcxt = base.fn_output.fn_mcxt = type->fn_input.fn_mcxt;
	get_type_category_preferred(base.typid, &(base.category), &ispreferred);
	get_typlenbyvalalign(base.typid, &(base.len), &(base.byval), &(base.align));

	for (int i = 0; i < nelems; i++)
		result->CreateDataProperty(context, i, ToValue(values[i], nulls[i], &base)).Check();

	pfree(values);
	pfree(nulls);

	return result;
}

static Local<v8::Value>
ToRecordValue(Datum datum, bool isnull, plv8_type *type)
{
	HeapTupleHeader	rec = DatumGetHeapTupleHeader(datum);
	Oid				tupType;
	int32			tupTypmod;
	TupleDesc		tupdesc;
	HeapTupleData	tuple;

	PG_TRY();
	{
		/* Extract type info from the tuple itself */
		tupType = HeapTupleHeaderGetTypeId(rec);
		tupTypmod = HeapTupleHeaderGetTypMod(rec);
		tupdesc = lookup_rowtype_tupdesc(tupType, tupTypmod);
	}
	PG_CATCH();
	{
		throw pg_error();
	}
	PG_END_TRY();

	Converter	conv(tupdesc);

	/* Build a temporary HeapTuple control structure */
	tuple.t_len = HeapTupleHeaderGetDatumLength(rec);
	ItemPointerSetInvalid(&(tuple.t_self));
	tuple.t_tableOid = InvalidOid;
	tuple.t_data = rec;

	Local<v8::Value> result = conv.ToValue(&tuple);

	ReleaseTupleDesc(tupdesc);

	return result;
}

Local<v8::String>
ToString(Datum value, plv8_type *type)
{
	int		encoding = GetDatabaseEncoding();
	char   *str;

	PG_TRY();
	{
		if (type->fn_output.fn_addr == NULL)
		{
			Oid		output_func;
			bool	isvarlen;

			getTypeOutputInfo(type->typid, &output_func, &isvarlen);
			fmgr_info_cxt(output_func, &type->fn_output, type->fn_output.fn_mcxt);
		}
		str = OutputFunctionCall(&type->fn_output, value);
	}
	PG_CATCH();
	{
		throw pg_error();
	}
	PG_END_TRY();

	Local<v8::String>	result =
		encoding == PG_UTF8
			? v8::String::NewFromUtf8(Isolate::GetCurrent(), str).ToLocalChecked()
			: ToString(str, strlen(str), encoding);
	pfree(str);

	return result;
}

Local<v8::String>
ToString(const char *str, int len, int encoding)
{
	char		   *utf8;
	Isolate		   *isolate = Isolate::GetCurrent();

	if (str == NULL) {
		return v8::String::NewFromUtf8(isolate, "(null)", NewStringType::kNormal, 6).ToLocalChecked();
	}
	if (len < 0)
		len = strlen(str);

	PG_TRY();
	{
		utf8 = (char *) pg_do_encoding_conversion(
					(unsigned char *) str, len, encoding, PG_UTF8);
	}
	PG_CATCH();
	{
		throw pg_error();
	}
	PG_END_TRY();

	if (utf8 != str)
		len = strlen(utf8);
	Local<v8::String> result = v8::String::NewFromUtf8(isolate, utf8, NewStringType::kNormal, len).ToLocalChecked();
	if (utf8 != str)
		pfree(utf8);
	return result;
}

/*
 * Convert utf8 text to database encoded text.
 * The result could be same as utf8 input, or palloc'ed one.
 */
char *
ToCString(const v8::String::Utf8Value &value)
{
	char *str = const_cast<char *>(*value);
	if (str == NULL)
		return NULL;

	int    encoding = GetDatabaseEncoding();
	if (encoding == PG_UTF8)
		return str;

	PG_TRY();
	{
		str = (char *) pg_do_encoding_conversion(
				(unsigned char *) str, strlen(str), PG_UTF8, encoding);
	}
	PG_CATCH();
	{
		throw pg_error();
	}
	PG_END_TRY();

	return str;
}

/*
 * Convert utf8 text to database encoded text.
 * The result is always palloc'ed one.
 */
char *
ToCStringCopy(const v8::String::Utf8Value &value)
{
	char *str;
	const char *utf8 = *value;
	if (utf8 == NULL)
		return NULL;

	PG_TRY();
	{
		int	encoding = GetDatabaseEncoding();
		str = (char *) pg_do_encoding_conversion(
				(unsigned char *) utf8, strlen(utf8), PG_UTF8, encoding);
		if (str == utf8)
			str = pstrdup(utf8);
	}
	PG_CATCH();
	{
		throw pg_error();
	}
	PG_END_TRY();

	return str;
}

/*
 * Since v8 represents a Date object using a double value in msec from unix epoch,
 * we need to shift the epoch and adjust the time unit.
 */
static double
TimestampTzToEpoch(TimestampTz tm)
{
	double		epoch;

	// TODO: check if TIMESTAMP_NOBEGIN or NOEND
#ifdef HAVE_INT64_TIMESTAMP
	epoch = (double) tm / 1000.0;
#else
	epoch = (double) tm * 1000.0;
#endif

	return epoch + (POSTGRES_EPOCH_JDATE - UNIX_EPOCH_JDATE) * 86400000.0;
}

static Datum
EpochToTimestampTz(double epoch)
{
	epoch -= (POSTGRES_EPOCH_JDATE - UNIX_EPOCH_JDATE) * 86400000.0;

#ifdef HAVE_INT64_TIMESTAMP
	return Int64GetDatum((int64) epoch * 1000);
#else
	return Float8GetDatum(epoch / 1000.0);
#endif
}

static double
DateToEpoch(DateADT date)
{
	double		epoch;

	// TODO: check if DATE_NOBEGIN or NOEND
#ifdef HAVE_INT64_TIMESTAMP
	epoch = (double) date * USECS_PER_DAY / 1000.0;
#else
	epoch = (double) date * SECS_PER_DAY * 1000.0;
#endif

	return epoch + (POSTGRES_EPOCH_JDATE - UNIX_EPOCH_JDATE) * 86400000.0;
}

static Datum
EpochToDate(double epoch)
{
	epoch -= (POSTGRES_EPOCH_JDATE - UNIX_EPOCH_JDATE) * 86400000.0;

#ifdef HAVE_INT64_TIMESTAMP
	epoch = (epoch * 1000) / USECS_PER_DAY;
#else
    epoch = (epoch / 1000) / SECS_PER_DAY;
#endif
	PG_RETURN_DATEADT((DateADT) epoch);
}

CString::CString(Handle<v8::Value> value)
	: m_utf8(Isolate::GetCurrent(),
			 EnsureStringForCString(Isolate::GetCurrent(), value)),
	  m_str(NULL)
{
	if (*m_utf8 == NULL)
		throw js_error("failed to convert value to string");
	m_str = ToCString(m_utf8);
}

CString::~CString()
{
	if (m_str != NULL && m_str != *m_utf8)
		pfree(m_str);
}

bool CString::toStdString(v8::Handle<v8::Value> value, std::string &out)
{
	if(value.IsEmpty()) {
		return false;
	}
	Isolate* isolate = Isolate::GetCurrent();
	Local<Context>		context = isolate->GetCurrentContext();

	// this is kind of gross, but there's a potential for IsEmpty() to be false
	// and the MaybeLocal version of ToString() to be empty
	MaybeLocal<v8::String> val2 = value->ToString(context);

	if (val2.IsEmpty()) {
		return false;
	}

	v8::String::Utf8Value utf8(isolate, val2.ToLocalChecked());

	if(*utf8) {
		out = *utf8;
		return true;
	}
	return false;
}
