#pragma once

#include "duckdb.hpp"

namespace duckdb {
namespace typed_ai {

//! A photo given as a row's input: a BLOB holding a PNG or JPEG file, e.g. `content` from read_blob('*.jpg').
struct Image {
	//! "png", "jpg", "gif", "webp" or "heic"; empty for any other value.
	string format;
	idx_t width = 0;
	idx_t height = 0;

	//! Reads the format and size from the file's first bytes. Nothing is decoded.
	static Image Of(const Value &value);
	bool IsPhoto() const {
		return !format.empty();
	}
};

//! A photo sent with a request. The row text names it by `ref`.
struct Photo {
	//! "photo-" and a hash of the bytes, so the same file always gets the same name.
	string ref;
	Image image;
	shared_ptr<const string> bytes;

	//! False when `value` is not a photo (any format Image::Of knows).
	static bool Of(const Value &value, Photo &photo);
};

//! The file as base64 text, and its web type ("image/jpeg").
string Base64Of(const Photo &photo);
string MimeTypeOf(const Photo &photo);

//! Adds `photo` unless one with the same ref is already there.
void AddPhoto(vector<Photo> &photos, const Photo &photo);

} // namespace typed_ai
} // namespace duckdb
