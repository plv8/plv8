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
#include "miscadmin.h"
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
				SetProperty(container, count, JsonbIterate(it, obj));
				count++;
			} else {
				SetProperty(container, key, JsonbIterate(it, obj));
			}
      break;

    case WJB_END_OBJECT:
      return container;

      break;

    case WJB_BEGIN_ARRAY:
			obj = v8::Array::New(isolate);
			if (container->IsArray()) {
				SetProperty(container, count, JsonbIterate(it, obj));
				count++;
			} else {
				SetProperty(container, key, JsonbIterate(it, obj));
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
			SetProperty(container, key, GetJsonbValue(&val));
      break;

    case WJB_ELEM:
      // array element
			SetProperty(container, count, GetJsonbValue(&val));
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

/* The objects and arrays around the one being converted to jsonb */
typedef struct JsonbParent
{
	Local<v8::Object>		object;
	const struct JsonbParent *parent;
} JsonbParent;

#if PG_VERSION_NUM >= 190000
static JsonbValue *
JsonbObjectFromObject(JsonbInState *pstate, Local<v8::Object> object, const JsonbParent *parent);
static JsonbValue *
JsonbArrayFromArray(JsonbInState *pstate, Local<v8::Object> object, const JsonbParent *parent);
#else
static JsonbValue *
JsonbObjectFromObject(JsonbParseState **pstate, Local<v8::Object> object, const JsonbParent *parent);
static JsonbValue *
JsonbArrayFromArray(JsonbParseState **pstate, Local<v8::Object> object, const JsonbParent *parent);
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

/*
 * Refuse to convert circular structures, like JSON.stringify() does, and ones
 * nested so deeply that we would run out of stack.
 */
static void
CheckJsonbNesting(Local<v8::Object> object, const JsonbParent *parent)
{
	for (; parent != NULL; parent = parent->parent)
	{
		if (parent->object->StrictEquals(object))
			throw js_error("cannot convert circular structure to jsonb");
	}

	PG_TRY();
	{
		check_stack_depth();
	}
	PG_CATCH();
	{
		throw pg_error();
	}
	PG_END_TRY();
}

/*
 * Fill in a jbvString from a JS string.  The length has to be that of the
 * converted copy, not of the UTF-8 original: they differ when the database
 * encoding is not UTF-8.  An embedded NUL cannot be represented in jsonb (or
 * in the NUL-terminated copy), so reject it the way jsonb_in() does.
 */
static void
SetJsonbString(JsonbValue *val, const v8::String::Utf8Value &utf8)
{
	PG_TRY();
	{
		if (*utf8 != NULL && strlen(*utf8) != (size_t) utf8.length())
			ereport(ERROR,
					(errcode(ERRCODE_UNTRANSLATABLE_CHARACTER),
					 errmsg("unsupported Unicode escape sequence"),
					 errdetail("\\u0000 cannot be converted to text.")));
	}
	PG_CATCH();
	{
		throw pg_error();
	}
	PG_END_TRY();

	char	   *str = ToCStringCopy(utf8);

	if (str == NULL)
		throw js_error("could not convert value to string");
	val->type = jbvString;
	val->val.string.val = str;
	val->val.string.len = strlen(str);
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
		v8::String::Utf8Value utf8(isolate, ToJSString(value));
		SetJsonbString(&val, utf8);
	} else {
		if (value->IsBoolean()) {
			val.type = jbvBool;
			val.val.boolean = value->BooleanValue(isolate);
		} else if (value->IsNull()) {
			val.type = jbvNull;
		} else if (value->IsUndefined()) {
			return NULL;
		} else if (value->IsString()) {
			v8::String::Utf8Value utf8(isolate, ToJSString(value));
			SetJsonbString(&val, utf8);
		} else if (value->IsNumber()) {
			if (value->IsInt32()) {
				int32 iv = value->Int32Value(context).ToChecked();
				val.val.numeric = DatumGetNumeric(DirectFunctionCall1(int4_numeric, Int32GetDatum(iv)));
				val.type = jbvNumeric;
			} else if (value->IsUint32()) {
				int64 iv = (int64) value->Uint32Value(context).ToChecked();
				val.val.numeric = DatumGetNumeric(DirectFunctionCall1(int8_numeric, Int64GetDatum(iv)));
				val.type = jbvNumeric;
			} else {
				float8 fv = (float8) value->NumberValue(context).ToChecked();

				val.val.numeric = DatumGetNumeric(DirectFunctionCall1(float8_numeric, Float8GetDatum(fv)));
				val.type = jbvNumeric;
			}
		} else if (value->IsDate()) {
			double t = Local<v8::Date>::Cast(value)->ValueOf();
			if (isnan(t)) {
				val.type = jbvNull;
			} else {
				val.val.string.val = TimeAs8601(t);
				val.val.string.len = strlen(val.val.string.val);
				val.type = jbvString;
			}
		} else {
			LogType(value, false);
			v8::String::Utf8Value utf8(isolate, ToJSString(value));
			SetJsonbString(&val, utf8);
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
JsonbArrayFromArray(JsonbInState *pstate, Local<v8::Object> object, const JsonbParent *parent) {
#else
JsonbArrayFromArray(JsonbParseState **pstate, Local<v8::Object> object, const JsonbParent *parent) {
#endif
	CheckJsonbNesting(object, parent);
	JsonbParent self = { object, parent };
#if PG_VERSION_NUM >= 190000
	pushJsonbValue(pstate, WJB_BEGIN_ARRAY, NULL);
	JsonbValue *val = pstate->result;
#else
	JsonbValue *val = pushJsonbValue(pstate, WJB_BEGIN_ARRAY, NULL);
#endif
	Local<v8::Array> a = Local<v8::Array>::Cast(object);
	for (size_t i = 0; i < a->Length(); i++) {
		Local<v8::Value> o = GetProperty(a, i);

		if (o->IsDate()) {
			val = JsonbFromValue(pstate, o, WJB_ELEM);
		} else if (o->IsArray()) {
			val = JsonbArrayFromArray(pstate, Local<v8::Array>::Cast(o), &self);
		} else if (o->IsObject()) {
			val = JsonbObjectFromObject(pstate, Local<v8::Object>::Cast(o), &self);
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
JsonbObjectFromObject(JsonbInState *pstate, Local<v8::Object> object, const JsonbParent *parent) {
#else
JsonbObjectFromObject(JsonbParseState **pstate, Local<v8::Object> object, const JsonbParent *parent) {
#endif
	Isolate *isolate = Isolate::GetCurrent();
	Local<Context>		context = isolate->GetCurrentContext();
	CheckJsonbNesting(object, parent);
	JsonbParent self = { object, parent };
#if PG_VERSION_NUM >= 190000
	pushJsonbValue(pstate, WJB_BEGIN_OBJECT, NULL);
	JsonbValue *val = pstate->result;
#else
	JsonbValue *val = pushJsonbValue(pstate, WJB_BEGIN_OBJECT, NULL);
#endif
	TryCatch try_catch(isolate);
	Local<Array> arr;

	if (!object->GetOwnPropertyNames(context).ToLocal(&arr))
		throw js_error(try_catch);

	for (size_t i = 0; i < arr->Length(); i++) {
		Local<v8::Value> v = arr->Get(context, i).ToLocalChecked();
		val = JsonbFromValue(pstate, v, WJB_KEY);
		Local<v8::Value> o = GetProperty(object, v);

		if (o->IsDate()) {
			val = JsonbFromValue(pstate, o, WJB_VALUE);
		} else if (o->IsArray()) {
			val = JsonbArrayFromArray(pstate, Local<v8::Array>::Cast(o), &self);
		} else if (o->IsObject()) {
			val = JsonbObjectFromObject(pstate, Local<v8::Object>::Cast(o), &self);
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
  JsonbValue *val;

	try {
	if (object->IsArray()) {
		val = JsonbArrayFromArray(&pstate, object, NULL);
	} else if (object->IsObject() && !object->IsDate()) {
		val = JsonbObjectFromObject(&pstate, object, NULL);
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
	} catch (...) {
		/*
		 * Don't leave the caller in our context.  It isn't deleted here, as
		 * the error's message may live in it; it goes away with its parent.
		 */
		MemoryContextSwitchTo(oldcontext);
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

	buffer = v8::ArrayBuffer::New(isolate, byte_size);
	if (buffer.IsEmpty())
	{
		return {};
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
	if (array->InternalFieldCount() < 2)
	{
		throw js_error("unexpected typed array layout");
	}
	/*
	 * Record only what *kind* of PostgreSQL value this array represents
	 * (a bytea's raw bytes, vs. an int2/int4/float4/float8/int8 array's
	 * elements) -- ToArrayDatum()/ToScalarDatum() use that to decide
	 * whether this typed array is an acceptable source for a value of a
	 * particular destination type.  Deliberately keep no PostgreSQL
	 * pointer here at all: this JS object can be kept alive by script
	 * (e.g. stashed in a global) well past the end of the call that
	 * created it, and by then the PostgreSQL allocation `data` was
	 * copied from can have been released and its memory context's space
	 * reused for something else entirely, making any such pointer stale
	 * and unsafe to dereference.  The data itself lives on safely in
	 * V8's own backing store, copied below.
	 */
	array->SetInternalField(1, Int32::New(isolate, array_type));

	// needs to be a copy, as the data could go away
	memcpy(buffer->GetBackingStore()->Data(), data, byte_size);

	return array;
}

/*
 * Is value a typed array made by CreateExternalArray() to represent a
 * PostgreSQL array's elements (as opposed to a bytea's raw bytes) of the
 * given PostgreSQL element type?  A typed array made from JavaScript
 * (e.g. new Int32Array(...)) carries no such tag and never matches here;
 * ToArrayDatum() then falls back to its ordinary "not an Array" rejection,
 * exactly as it already did before CreateExternalArray() existed.
 *
 * This only ever inspects the *kind tag* in internal field 1, which is
 * just a small integer, never a PostgreSQL pointer: the typed array's
 * actual element data is read straight from its own V8 backing store
 * (which outlives any particular PostgreSQL allocation), not from any
 * stored native pointer. See CreateExternalArray() for why no such
 * pointer is kept at all.
 */
static bool
ExternalArrayMatchesElementType(Handle<v8::Value> value, Oid dest_elemtype)
{
	if (!value->IsTypedArray())
		return false;

	Handle<Object> object = Handle<Object>::Cast(value);

	if (object->InternalFieldCount() < 2 ||
		!object->GetInternalField(1)->IsInt32())
		return false;

	Oid source_elemtype;
	switch (object->GetInternalField(1).As<Int32>()->Value())
	{
	case kExternalShortArray:	source_elemtype = INT2OID; break;
	case kExternalIntArray:	source_elemtype = INT4OID; break;
	case kExternalFloatArray:	source_elemtype = FLOAT4OID; break;
	case kExternalDoubleArray:	source_elemtype = FLOAT8OID; break;
	case kExternalInt64Array:	source_elemtype = INT8OID; break;
	default:					return false; /* a bytea's bytes, not an array's elements */
	}

	return source_elemtype == dest_elemtype;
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
	if (type->category == TYPCATEGORY_COMPOSITE)
		return ToRecordDatum(value, isnull, type);

	if (value->IsUndefined() || value->IsNull())
	{
		*isnull = true;
		return (Datum) 0;
	}

	*isnull = false;
	switch (type->typid)
	{
	case OIDOID:
		if (value->IsNumber())
			return ObjectIdGetDatum(value->Uint32Value(isolate->GetCurrentContext()).ToChecked());
		break;
	case BOOLOID:
		if (value->IsBoolean())
			return BoolGetDatum(value->BooleanValue(isolate));
		break;
	case INT2OID:
		if (value->IsNumber())
#ifdef CHECK_INTEGER_OVERFLOW
			return DirectFunctionCall1(int82,
					Int64GetDatum(value->IntegerValue()));
#else
			return Int16GetDatum((int16) value->Int32Value(isolate->GetCurrentContext()).ToChecked());
#endif
		break;
	case INT4OID:
		if (value->IsNumber())
#ifdef CHECK_INTEGER_OVERFLOW
			return DirectFunctionCall1(int84,
					Int64GetDatum(value->IntegerValue()));
#else
			return Int32GetDatum((int32) value->Int32Value(isolate->GetCurrentContext()).ToChecked());
#endif
		break;
	case INT8OID:
		if (value->IsBigInt()) {
			BigInt *b = BigInt::Cast(*value);
			return Int64GetDatum((int64) b->Int64Value());
		}
		if (value->IsNumber())
			return Int64GetDatum((int64) value->IntegerValue(isolate->GetCurrentContext()).ToChecked());
		break;
	case FLOAT4OID:
		if (value->IsNumber())
			return Float4GetDatum((float4) value->NumberValue(isolate->GetCurrentContext()).ToChecked());
		break;
	case FLOAT8OID:
		if (value->IsNumber())
			return Float8GetDatum((float8) value->NumberValue(isolate->GetCurrentContext()).ToChecked());
		break;
	case NUMERICOID:
		if (value->IsBigInt()) {
			v8::String::Utf8Value utf8(isolate, value->ToString(isolate->GetCurrentContext()).ToLocalChecked());
			return DirectFunctionCall3(numeric_in, (Datum) *utf8, ObjectIdGetDatum(InvalidOid), Int32GetDatum((int32) -1));
		}
		if (value->IsNumber())
			return DirectFunctionCall1(float8_numeric,
					Float8GetDatum((float8) value->NumberValue(isolate->GetCurrentContext()).ToChecked()));
		break;
	case DATEOID:
		if (value->IsDate())
			return EpochToDate(Handle<v8::Date>::Cast(value)->ValueOf());
		break;
	case TIMESTAMPOID:
	case TIMESTAMPTZOID:
		if (value->IsDate())
			return EpochToTimestampTz(Handle<v8::Date>::Cast(value)->ValueOf());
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

	/* Use lexical cast for non-numeric types. */
	CString		str(ToJSString(value));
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
	Handle<v8::Object>	source;
	plv8_type	elemtype = { 0 };

	if (value->IsUndefined() || value->IsNull())
	{
		*isnull = true;
		return (Datum) 0;
	}

	/*
	 * For an ordinary array type, "type" already describes the element type.
	 * The external array domains keep the domain's own type instead, so look
	 * up their element type to convert the elements and build the array.
	 */
	if (type->ext_array)
	{
		PG_TRY();
		{
			plv8_fill_type(&elemtype, get_element_type(getBaseType(type->typid)),
						   type->fn_input.fn_mcxt);
		}
		PG_CATCH();
		{
			throw pg_error();
		}
		PG_END_TRY();
		type = &elemtype;
	}

	if (value->IsTypedArray())
	{
		/*
		 * A typed array (such as CreateExternalArray() makes for the
		 * plv8_*array external-array domains) is not a JS Array, so the
		 * Array::Cast()/IsArray() check below would always reject it.
		 * Accept it here -- but only once ExternalArrayMatchesElementType()
		 * confirms it actually represents elements of the type being
		 * returned -- and read its elements the ordinary way below,
		 * through V8's own indexed Get(), rather than ever trusting a
		 * PostgreSQL pointer squirreled away at array-creation time: see
		 * CreateExternalArray() for why no such pointer is kept at all.
		 */
		if (!ExternalArrayMatchesElementType(value, type->typid))
			throw js_error("value is not an Array");

		source = Handle<v8::Object>::Cast(value);
		length = (int) Handle<v8::TypedArray>::Cast(value)->Length();
	}
	else
	{
		Handle<Array> array(Handle<Array>::Cast(value));
		if (array.IsEmpty() || !array->IsArray())
			throw js_error("value is not an Array");

		source = array;
		length = array->Length();
	}

	values = (Datum *) palloc(sizeof(Datum) * length);
	nulls = (bool *) palloc(sizeof(bool) * length);
	ndims[0] = length;
	for (int i = 0; i < length; i++) {
		Handle<v8::Value> elem = GetProperty(source, i);
		if (type->is_composite)
		{
			values[i] = ToRecordDatum(elem, &nulls[i], type);
		} else {
			values[i] = ToScalarDatum(elem, &nulls[i], type);
		}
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

	result = conv.ToDatum(value);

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
		return Number::New(isolate, DatumGetFloat8(
			DirectFunctionCall1(numeric_float8, datum)));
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
		void	   *p = PG_DETOAST_DATUM_COPY(datum);

		return CreateExternalArray(VARDATA_ANY(p),
								   kExternalUnsignedByteArray,
								   VARSIZE_ANY_EXHDR(p));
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
		return ToString(datum, type);
	}
}

static Local<v8::Value>
ToArrayValue(Datum datum, bool isnull, plv8_type *type)
{
	Datum	   *values;
	bool	   *nulls;
	int			nelems;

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
				/* an empty array has no dimensions, so a shorter header */
				int			data_bytes = ARR_SIZE(array) -
										ARR_OVERHEAD_NONULLS(ARR_NDIM(array));
				return CreateExternalArray(ARR_DATA_PTR(array),
									   type->ext_array,
									   data_bytes);
			}
		}

		throw js_error("NULL element, or multi-dimension array not allowed"
						" in external array type");
	}

	deconstruct_array(DatumGetArrayTypeP(datum),
						type->typid, type->len, type->byval, type->align,
						&values, &nulls, &nelems);
	Local<Array>  result = Array::New(Isolate::GetCurrent(), nelems);
	plv8_type base = { 0 };
	bool    ispreferred;

	base.typid = type->typid;
	if (base.typid == RECORDARRAYOID)
		base.typid = RECORDOID;

	base.fn_input.fn_mcxt = base.fn_output.fn_mcxt = type->fn_input.fn_mcxt;
	get_type_category_preferred(base.typid, &(base.category), &ispreferred);
	get_typlenbyvalalign(base.typid, &(base.len), &(base.byval), &(base.align));

	for (int i = 0; i < nelems; i++)
		SetProperty(result, i, ToValue(values[i], nulls[i], &base));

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
	if (isnan(epoch))
		throw js_error("invalid Date");

	epoch -= (POSTGRES_EPOCH_JDATE - UNIX_EPOCH_JDATE) * 86400000.0;

#ifdef HAVE_INT64_TIMESTAMP
	Timestamp	result = (int64) epoch * 1000;

	/* JS dates start long before the first one PostgreSQL supports */
	if (!IS_VALID_TIMESTAMP(result))
		throw js_error("timestamp out of range");
	return TimestampGetDatum(result);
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
	if (isnan(epoch))
		throw js_error("invalid Date");

	epoch -= (POSTGRES_EPOCH_JDATE - UNIX_EPOCH_JDATE) * 86400000.0;

	/* Round down, so that times before 2000 don't end up on the next day. */
	DateADT		result = (DateADT) floor(epoch / 86400000.0);

	if (!IS_VALID_DATE(result))
		throw js_error("date out of range");
	return DateADTGetDatum(result);
}

Local<v8::Value>
GetProperty(Local<Object> object, Local<v8::Value> key)
{
	Isolate			   *isolate = Isolate::GetCurrent();
	TryCatch			try_catch(isolate);
	Local<v8::Value>	result;

	if (!object->Get(isolate->GetCurrentContext(), key).ToLocal(&result))
		throw js_error(try_catch);
	return result;
}

Local<v8::Value>
GetProperty(Local<Object> object, uint32_t index)
{
	Isolate			   *isolate = Isolate::GetCurrent();
	TryCatch			try_catch(isolate);
	Local<v8::Value>	result;

	if (!object->Get(isolate->GetCurrentContext(), index).ToLocal(&result))
		throw js_error(try_catch);
	return result;
}

void
SetProperty(Local<Object> object, Local<v8::Value> key, Local<v8::Value> value)
{
	Isolate			   *isolate = Isolate::GetCurrent();
	TryCatch			try_catch(isolate);

	if (object->Set(isolate->GetCurrentContext(), key, value).IsNothing())
		throw js_error(try_catch);
}

void
SetProperty(Local<Object> object, uint32_t index, Local<v8::Value> value)
{
	Isolate			   *isolate = Isolate::GetCurrent();
	TryCatch			try_catch(isolate);

	if (object->Set(isolate->GetCurrentContext(), index, value).IsNothing())
		throw js_error(try_catch);
}

Local<v8::String>
ToJSString(Local<v8::Value> value)
{
	Isolate			   *isolate = Isolate::GetCurrent();
	TryCatch			try_catch(isolate);
	Local<v8::String>	result;

	if (!value->ToString(isolate->GetCurrentContext()).ToLocal(&result))
		throw js_error(try_catch);
	return result;
}

int32
ToInt32(Local<v8::Value> value)
{
	Isolate			   *isolate = Isolate::GetCurrent();
	TryCatch			try_catch(isolate);
	int32_t				result;

	if (!value->Int32Value(isolate->GetCurrentContext()).To(&result))
		throw js_error(try_catch);
	return result;
}

int64
ToInteger(Local<v8::Value> value)
{
	Isolate			   *isolate = Isolate::GetCurrent();
	TryCatch			try_catch(isolate);
	int64_t				result;

	if (!value->IntegerValue(isolate->GetCurrentContext()).To(&result))
		throw js_error(try_catch);
	return result;
}

CString::CString(Handle<v8::Value> value) : m_utf8(Isolate::GetCurrent(), value)
{
	m_str = ToCString(m_utf8);
}

CString::~CString()
{
	if (m_str != *m_utf8)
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
