#include "typed_ai/fields.hpp"
#include "typed_ai/compat.hpp"

#include <cmath>

namespace duckdb {
namespace typed_ai {

namespace {

const char *SIGNATURE_HELP = "typed_fill needs its fields as a fixed struct, e.g. {item: 'VARCHAR', lost_on: 'DATE', "
                             "kind: ['bag', 'phone']}";

LogicalType OptionsType(const string &name, const Value &options) {
	auto &children = ListValue::GetChildren(options);
	if (children.empty()) {
		throw InvalidInputException("typed_ai: field '%s' has an empty list of allowed values", name);
	}
	Vector values(LogicalType::VARCHAR, children.size());
	unordered_set<string> seen;
	for (idx_t i = 0; i < children.size(); i++) {
		auto text = children[i].IsNull() ? "" : children[i].ToString();
		if (text.empty() || !seen.insert(text).second) {
			throw InvalidInputException("typed_ai: the allowed values of field '%s' must be different and not empty",
			                            name);
		}
		values.SetValue(i, Value(text));
	}
	return LogicalType::ENUM(values, children.size());
}

//! Throws for types a model cannot sensibly write as JSON.
void CheckType(const string &name, const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::STRUCT:
		for (auto &child : StructType::GetChildTypes(type)) {
			CheckType(name + "." + Str(child.first), child.second);
		}
		return;
	case LogicalTypeId::LIST:
		return CheckType(name, ListType::GetChildType(type));
	case LogicalTypeId::VARCHAR:
	case LogicalTypeId::ENUM:
	case LogicalTypeId::BOOLEAN:
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ:
		return;
	default:
		if (!type.IsNumeric()) {
			throw InvalidInputException("typed_ai: field '%s' cannot be %s. Use text, numbers, BOOLEAN, DATE, TIME, "
			                            "TIMESTAMP, a list of allowed values, or lists and structs of these",
			                            name, type.ToString());
		}
	}
}

LogicalType ReadField(ClientContext &context, const string &name, const Value &field) {
	if (field.IsNull()) {
		throw InvalidInputException("typed_ai: field '%s' has no type", name);
	}
	switch (field.type().id()) {
	case LogicalTypeId::STRUCT: {
		child_list_t<LogicalType> children;
		auto &values = StructValue::GetChildren(field);
		for (idx_t i = 0; i < values.size(); i++) {
			auto &child = StructType::GetChildName(field.type(), i);
			children.emplace_back(child, ReadField(context, name + "." + Str(child), values[i]));
		}
		return LogicalType::STRUCT(std::move(children));
	}
	case LogicalTypeId::LIST:
		return OptionsType(name, field);
	case LogicalTypeId::VARCHAR: {
		auto type = TransformStringToLogicalType(StringValue::Get(field), context);
		CheckType(name, type);
		return type;
	}
	default:
		throw InvalidInputException("typed_ai: field '%s' must be a type name in quotes, or a list of allowed values",
		                            name);
	}
}

vector<string> EnumValues(const LogicalType &type) {
	vector<string> values;
	for (idx_t i = 0; i < EnumType::GetSize(type); i++) {
		values.push_back(EnumType::GetString(type, i).GetString());
	}
	return values;
}

string Describe(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::STRUCT: {
		vector<string> parts;
		for (auto &child : StructType::GetChildTypes(type)) {
			parts.push_back(Str(child.first) + ": " + Describe(child.second));
		}
		return "object {" + StringUtil::Join(parts, ", ") + "}";
	}
	case LogicalTypeId::LIST:
		return "list of " + Describe(ListType::GetChildType(type));
	case LogicalTypeId::ENUM:
		return "exactly one of: " + StringUtil::Join(EnumValues(type), " | ");
	case LogicalTypeId::VARCHAR:
		return "text";
	case LogicalTypeId::BOOLEAN:
		return "true or false";
	case LogicalTypeId::DATE:
		return "date as YYYY-MM-DD";
	case LogicalTypeId::TIME:
		return "time as HH:MM:SS";
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ:
		return "date and time as YYYY-MM-DD HH:MM:SS";
	default:
		return type.IsIntegral() ? "whole number" : "number";
	}
}

yyjson_mut_val *Schema(JsonWriter &w, const LogicalType &type, bool nullable) {
	auto schema = yyjson_mut_obj(w.doc);
	auto set_type = [&](const char *name) {
		if (!nullable) {
			yyjson_mut_obj_add_str(w.doc, schema, "type", name);
			return;
		}
		auto types = yyjson_mut_arr(w.doc);
		yyjson_mut_arr_add_str(w.doc, types, name);
		yyjson_mut_arr_add_str(w.doc, types, "null");
		yyjson_mut_obj_add_val(w.doc, schema, "type", types);
	};
	switch (type.id()) {
	case LogicalTypeId::STRUCT: {
		set_type("object");
		auto properties = yyjson_mut_obj(w.doc);
		auto required = yyjson_mut_arr(w.doc);
		for (auto &child : StructType::GetChildTypes(type)) {
			yyjson_mut_obj_add(properties, w.Str(Str(child.first)), Schema(w, child.second, true));
			yyjson_mut_arr_append(required, w.Str(Str(child.first)));
		}
		yyjson_mut_obj_add_val(w.doc, schema, "properties", properties);
		yyjson_mut_obj_add_val(w.doc, schema, "required", required);
		yyjson_mut_obj_add_bool(w.doc, schema, "additionalProperties", false);
		return schema;
	}
	case LogicalTypeId::LIST:
		set_type("array");
		yyjson_mut_obj_add_val(w.doc, schema, "items", Schema(w, ListType::GetChildType(type), false));
		return schema;
	case LogicalTypeId::ENUM: {
		set_type("string");
		auto values = yyjson_mut_arr(w.doc);
		for (auto &value : EnumValues(type)) {
			yyjson_mut_arr_append(values, w.Str(value));
		}
		if (nullable) {
			yyjson_mut_arr_append(values, yyjson_mut_null(w.doc));
		}
		yyjson_mut_obj_add_val(w.doc, schema, "enum", values);
		return schema;
	}
	case LogicalTypeId::BOOLEAN:
		set_type("boolean");
		return schema;
	default:
		set_type(type.IsIntegral() ? "integer" : type.IsNumeric() ? "number" : "string");
		return schema;
	}
}

//! Digits after the point that matter: 2.50 has 1, 1.25e1 has 1, 1e3 has 0. Anything but a plain number has 0.
idx_t DecimalPlaces(string number) {
	StringUtil::Trim(number);
	auto e = number.find_first_of("eE");
	auto digits = number.substr(0, e);
	auto last = digits.find_last_of("123456789");
	if (last == string::npos) {
		return 0;
	}
	auto point = MinValue<idx_t>(digits.find('.'), digits.size());
	// How far the last digit that matters is behind the point; below zero when it is in front.
	auto places = last > point ? int64_t(last - point) : -int64_t(point - last - 1);
	auto exponent = e == string::npos ? 0 : std::atoll(number.c_str() + e + 1);
	return idx_t(MaxValue<int64_t>(0, places - exponent));
}

string Written(yyjson_val *val) {
	if (yyjson_is_raw(val)) {
		return string(yyjson_get_raw(val), yyjson_get_len(val));
	}
	if (yyjson_is_str(val)) {
		return string(yyjson_get_str(val), yyjson_get_len(val));
	}
	size_t len = 0;
	char *text = yyjson_val_write(val, 0, &len);
	string result(text ? text : "", text ? len : 0);
	free(text);
	return result;
}

Value Read(const string &name, yyjson_val *val, const LogicalType &type) {
	if (yyjson_is_null(val)) {
		return Value(type);
	}
	auto misfit = [&]() {
		return InvalidInputException("the model's answer for '%s' is not %s", name, Describe(type));
	};
	if (type.id() == LogicalTypeId::STRUCT) {
		if (!yyjson_is_obj(val)) {
			throw misfit();
		}
		child_list_t<Value> children;
		for (auto &child : StructType::GetChildTypes(type)) {
			auto &field = Str(child.first);
			auto found = yyjson_obj_getn(val, field.c_str(), field.size());
			if (!found) {
				throw InvalidInputException("the model left out '%s'", field);
			}
			children.emplace_back(child.first, Read(field, found, child.second));
		}
		return Value::STRUCT(std::move(children));
	}
	if (type.id() == LogicalTypeId::LIST) {
		if (!yyjson_is_arr(val)) {
			throw misfit();
		}
		vector<Value> items;
		size_t idx, max;
		yyjson_val *item;
		yyjson_arr_foreach(val, idx, max, item) {
			items.push_back(Read(name, item, ListType::GetChildType(type)));
		}
		return Value::LIST(ListType::GetChildType(type), std::move(items));
	}
	auto text = Written(val);
	// 3.5 for a whole number is a misfit: a cast would round it without a word.
	bool whole = type.IsIntegral();
	bool rounds = (whole || type.id() == LogicalTypeId::DECIMAL) &&
	              DecimalPlaces(text) > (whole ? 0 : idx_t(DecimalType::GetScale(type)));
	Value result;
	if (yyjson_is_ctn(val) || rounds || !TryCast(Value(text), type, result)) {
		throw misfit();
	}
	return result;
}

} // namespace

LogicalType ReadFields(ClientContext &context, const Value &signature) {
	if (signature.IsNull() || signature.type().id() != LogicalTypeId::STRUCT) {
		throw InvalidInputException("typed_ai: %s", SIGNATURE_HELP);
	}
	return ReadField(context, "fields", signature);
}

string FieldLines(const LogicalType &fields) {
	string lines;
	for (auto &child : StructType::GetChildTypes(fields)) {
		lines += "- " + Str(child.first) + ": " + Describe(child.second) + "\n";
	}
	return lines;
}

yyjson_mut_val *FieldsSchema(JsonWriter &w, const LogicalType &fields) {
	return Schema(w, fields, false);
}

Value ReadFilled(const string &json, const LogicalType &fields) {
	JsonDoc parsed(json, true);
	if (!parsed.doc || !yyjson_is_obj(parsed.Root())) {
		throw InvalidInputException("the model did not write the fields as JSON (does this server support "
		                            "json_schema?)");
	}
	return Read("fields", parsed.Root(), fields);
}

namespace {

//! Digits, fractions and number signs outside ASCII, as in ٣.٥ and -½. `text[i]` starts a UTF-8 character.
bool IsForeignNumber(const string &text, idx_t i) {
	auto byte = [&](idx_t n) {
		return i + n < text.size() ? uint32_t(uint8_t(text[i + n]) & 0x3F) : 0;
	};
	auto lead = uint8_t(text[i]);
	uint32_t c = 0;
	if (lead >= 0xF0) {
		c = (uint32_t(lead & 0x07) << 18) | (byte(1) << 12) | (byte(2) << 6) | byte(3);
	} else if (lead >= 0xE0) {
		c = (uint32_t(lead & 0x0F) << 12) | (byte(1) << 6) | byte(2);
	} else if (lead >= 0xC0) {
		c = (uint32_t(lead & 0x1F) << 6) | byte(1);
	}
	static const uint32_t RANGES[][2] = {
	    {0xB2, 0xB3},     {0xB9, 0xB9},     {0xBC, 0xBE},      {0x660, 0x669},   {0x6F0, 0x6F9},   {0x7C0, 0x7C9},
	    {0xE50, 0xE59},   {0xED0, 0xED9},   {0xF20, 0xF33},    {0x1040, 0x1049}, {0x17E0, 0x17E9}, {0x1810, 0x1819},
	    {0x2070, 0x2089}, {0x2150, 0x2189}, {0x2460, 0x249B},  {0x24EA, 0x24FF}, {0x2776, 0x2793}, {0x3007, 0x3007},
	    {0x3021, 0x3029}, {0xFF10, 0xFF19}, {0x1D7CE, 0x1D7FF}};
	for (auto &range : RANGES) {
		if (c >= range[0] && c <= range[1]) {
			return true;
		}
	}
	return c >= 0x966 && c <= 0xDEF && (c & 0x7F) >= 0x66 && (c & 0x7F) <= 0x6F; // the scripts of India
}

//! Text for comparing readings: lower case with single spaces. Words without a digit lose their marks and spaces too,
//! but for + and #, as in C++; next to a digit every mark counts, as in -5, $.5 and "rooms 1, 2".
string Loose(const string &text) {
	string spaced, letters;
	bool digits = false;
	for (idx_t i = 0; i < text.size(); i++) {
		auto c = StringUtil::CharacterToLower(text[i]);
		if (StringUtil::CharacterIsSpace(c)) {
			if (!spaced.empty() && spaced.back() != ' ') {
				spaced += ' ';
			}
			continue;
		}
		spaced += c;
		digits = digits || StringUtil::CharacterIsDigit(c) || IsForeignNumber(text, i);
		if (text.compare(i, 2, "\xE2\x80") == 0 && i + 2 < text.size()) { // curly quotes and long dashes
			spaced += text.substr(i + 1, 2);
			i += 2;
		} else if (StringUtil::CharacterIsAlphaNumeric(c) || c == '+' || c == '#' || (uint8_t(c) & 0x80)) {
			letters += c;
		}
	}
	StringUtil::Trim(spaced);
	return digits || letters.empty() ? spaced : letters;
}

const vector<Value> &Children(const Value &value) {
	return value.type().id() == LogicalTypeId::LIST ? ListValue::GetChildren(value) : StructValue::GetChildren(value);
}

} // namespace

string Essence(const Value &value) {
	if (value.IsNull()) {
		return "null";
	}
	auto id = value.type().id();
	if (id != LogicalTypeId::LIST && id != LogicalTypeId::STRUCT) {
		auto text = id == LogicalTypeId::VARCHAR ? Loose(value.ToString()) : value.ToString();
		text = text == "-0.0" ? "0.0" : text;
		return to_string(text.size()) + ":" + text; // the length keeps neighbours apart
	}
	vector<string> parts;
	for (auto &child : Children(value)) {
		parts.push_back(Essence(child));
	}
	if (id == LogicalTypeId::LIST) {
		std::sort(parts.begin(), parts.end());
	}
	return "[" + StringUtil::Join(parts, ",") + "]";
}

idx_t CountFilled(const Value &value) {
	if (value.IsNull()) {
		return 0;
	}
	if (!value.type().IsNested()) {
		return 1;
	}
	idx_t count = 0;
	for (auto &child : Children(value)) {
		count += CountFilled(child);
	}
	return count;
}

} // namespace typed_ai
} // namespace duckdb
