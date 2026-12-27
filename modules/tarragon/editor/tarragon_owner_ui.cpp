/**************************************************************************/
/*  tarragon_owner_ui.cpp                                                 */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

// Stage 6 of the owner: the page (ui/tarragon_page.html). An MCP client shows it in
// the conversation, and a browser gets it from the owner's port. It works with
// the same tools as everybody else. What it needs beyond them is the content of
// pictures and sounds, which it can only get as text.

#include "tarragon_owner.h"

#include "tarragon_page.gen.h"

#include "core/crypto/crypto_core.h"
#include "core/io/file_access.h"
#include "core/io/image.h"

static const char *PAGE_URI = "ui://tarragon/page.html";
static const int PIECE_MAX = 1024 * 1024;
static const uint64_t FILE_MAX = 48 * 1024 * 1024;

void TarragonOwner::_register_page() {
	TarragonServer::Page page;
	page.uri = PAGE_URI;
	page.name = "Tarragon page";
	page.description = "Tables of resources and scenes, import settings, pictures, runs and problems of this Godot project.";
	page.text = String::utf8((const char *)_tarragon_page, _tarragon_page_size);
	Dictionary ui;
	ui["prefersBorder"] = true;
	page.meta["ui"] = ui;
	server.set_page(page);
}

Dictionary TarragonOwner::_page_meta(bool p_only_page) {
	Dictionary ui;
	Dictionary meta;
	if (p_only_page) {
		Array visibility;
		visibility.push_back("app");
		ui["visibility"] = visibility;
	} else {
		ui["resourceUri"] = PAGE_URI;
		meta["ui/resourceUri"] = PAGE_URI; // The key of the first revision.
	}
	meta["ui"] = ui;
	return meta;
}

void TarragonOwner::_ui_command(const TarragonServer::Request &p_request) {
	Dictionary result;
	result["ok"] = true;
	result["view"] = p_request.params.get("view", "tables");
	result["note"] = "A client that supports MCP Apps shows the page to the user now. In another client, \"tarragon ui\" on the command line opens it in a browser. The page says what the user changes there. It has no content for you to read: use tarragon_table, tarragon_import and the others for that.";
	server.reply(p_request.client, p_request.id, result);
}

// A picture or a sound as base64, in pieces. Pictures are scaled down and packed
// again, since clients limit how much a tool may answer.
void TarragonOwner::_ui_file_command(const TarragonServer::Request &p_request) {
	auto refuse = [&](const String &p_message) {
		server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_INVALID_PARAMS, p_message, TarragonServer::EXIT_USAGE);
	};
	String path = String(p_request.params.get("path", "")).replace("\\", "/").simplify_path();
	const int width = CLAMP(int(p_request.params.get("width", 0)), 0, 4096);
	const int offset = MAX(0, int(p_request.params.get("offset", 0)));
	const int piece = CLAMP(int(p_request.params.get("piece", 24000)), 1000, PIECE_MAX) / 3 * 3;

	// Files of the project and what Tarragon has drawn. Nothing else on the machine.
	const bool of_project = path.begins_with("res://") && !path.contains("..") && !path.begins_with("res://.godot");
	const bool drawn = path.to_lower().begins_with(data_dir.replace("\\", "/").to_lower() + "/") && !path.contains("..");
	static const char *PICTURES[] = { "png", "jpg", "jpeg", "webp", "svg", "bmp", "tga" };
	const String extension = path.get_extension().to_lower();
	bool is_picture = false;
	for (const char *each : PICTURES) {
		is_picture = is_picture || extension == each;
	}
	const bool is_sound = extension == "wav" || extension == "ogg" || extension == "mp3";
	if ((!of_project && !drawn) || (!is_picture && !is_sound)) {
		refuse("The page can have pictures and sounds of the project, and the pictures Tarragon made.");
		return;
	}
	if (!FileAccess::exists(path)) {
		refuse(vformat("%s does not exist.", path));
		return;
	}
	const String key = vformat("%s|%d|%d|%d", path, width, FileAccess::get_modified_time(path), FileAccess::get_size(path));

	PageFile *file = nullptr;
	for (PageFile &each : page_files) {
		if (each.key == key) {
			file = &each;
		}
	}
	if (!file) {
		if (uint64_t(FileAccess::get_size(path)) > FILE_MAX) {
			refuse(vformat("%s is too large to show here.", path));
			return;
		}
		PageFile made;
		made.key = key;
		const Vector<uint8_t> original = FileAccess::get_file_as_bytes(path);
		const bool shows = extension == "png" || extension == "jpg" || extension == "jpeg" || extension == "webp";
		// A film is an animated WebP and stays as it is.
		if (is_picture && extension != "webp" && (!shows || original.size() > 20000 || width > 0)) {
			const Ref<Image> image = Image::load_from_file(path);
			if (image.is_null() || image->is_empty()) {
				refuse(vformat("%s is not a picture that can be read.", path));
				return;
			}
			if (width > 0 && image->get_width() > width) {
				image->resize(width, MAX(1, image->get_height() * width / image->get_width()), Image::INTERPOLATE_LANCZOS);
			}
			made.bytes = image->save_webp_to_buffer(true, 0.86f);
			made.mime = "image/webp";
		}
		if (made.bytes.is_empty()) {
			made.bytes = original;
			made.mime = is_sound ? (extension == "mp3" ? "audio/mpeg" : "audio/" + extension) : (extension.begins_with("jp") ? String("image/jpeg") : (extension == "svg" ? String("image/svg+xml") : "image/" + extension));
		}
		page_files.push_back(made);
		if (page_files.size() > 6) {
			page_files.remove_at(0);
		}
		file = &page_files.write[page_files.size() - 1];
	}

	const int size = file->bytes.size();
	const int end = MIN(size, offset + piece);
	Dictionary result;
	result["mime"] = file->mime;
	result["size"] = size;
	result["data"] = offset < end ? CryptoCore::b64_encode_str(file->bytes.ptr() + offset, end - offset) : String();
	result["next"] = end < size ? end : 0;
	server.reply_plain(p_request.client, p_request.id, result);
}
