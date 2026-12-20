// This file is a custom addition to AyuGramUpToDate (AyuGram Desktop fork).
//
// Licensed under the GNU General Public License v3.0 (same as the project).
// Written with the assistance of an LLM.
//
// Copyright @Lelst, 2026
#include "ayu/archive/ayu_archive.h"

#include "ayu/archive/ayu_archive_media.h"
#include "ayu/ayu_settings.h"
#include "ayu/libs/json.hpp"
#include "ayu/libs/sqlite/sqlite3.h"
#include "ayu/utils/ayu_mapper.h"
#include "ayu/utils/telegram_helpers.h"
#include "base/unixtime.h"
#include "data/data_channel.h"
#include "data/data_chat.h"
#include "data/data_document.h"
#include "data/data_forum_topic.h"
#include "data/data_media_types.h"
#include "data/data_peer.h"
#include "data/data_photo.h"
#include "data/data_session.h"
#include "data/data_user.h"
#include "history/history.h"
#include "history/history_item.h"
#include "history/history_item_components.h"
#include "history/history_item_edition.h"
#include "iv/iv_rich_page.h"
#include "main/main_session.h"

#include <crl/crl_on_main.h>
#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QDirIterator>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>

#include <algorithm>
#include <atomic>
#include <mutex>

namespace AyuArchive {
namespace {

constexpr auto kSchemaVersion = 1;

std::mutex gArchiveMutex;
sqlite3 *gDb = nullptr;
QString gOpenedDbPath;
bool gQuitConnected = false;

std::atomic<uint64> gGeneration{ 1 };
std::atomic<uint64> gSyntheticIdEpoch{ 1 };

rpl::event_stream<> &ChangesStream() {
	static auto stream = rpl::event_stream<>();
	return stream;
}

void NotifyChanges() {
	crl::on_main([] {
		ChangesStream().fire({});
	});
}

class Statement final {
public:
	Statement(sqlite3 *db, const char *sql) {
		if (db && sqlite3_prepare_v2(db, sql, -1, &_stmt, nullptr) != SQLITE_OK) {
			LOG(("AyuArchive: Failed to prepare SQL (%1): %2")
				.arg(QString::fromLatin1(sql),
					QString::fromUtf8(sqlite3_errmsg(db))));
			_stmt = nullptr;
		}
	}

	Statement(const Statement &) = delete;
	Statement &operator=(const Statement &) = delete;

	~Statement() {
		if (_stmt) {
			sqlite3_finalize(_stmt);
		}
	}

	[[nodiscard]] bool valid() const {
		return (_stmt != nullptr);
	}

	[[nodiscard]] sqlite3_stmt *get() const {
		return _stmt;
	}

private:
	sqlite3_stmt *_stmt = nullptr;

};

void BindText(sqlite3_stmt *stmt, int index, const std::string &value) {
	sqlite3_bind_text(
		stmt,
		index,
		value.data(),
		int(value.size()),
		SQLITE_TRANSIENT);
}

void BindQString(sqlite3_stmt *stmt, int index, const QString &value) {
	BindText(stmt, index, value.toStdString());
}

void BindBlob(sqlite3_stmt *stmt, int index, const std::vector<char> &value) {
	if (value.empty()) {
		sqlite3_bind_blob(stmt, index, "", 0, SQLITE_STATIC);
	} else {
		sqlite3_bind_blob(
			stmt,
			index,
			value.data(),
			int(value.size()),
			SQLITE_TRANSIENT);
	}
}

[[nodiscard]] std::string ReadText(sqlite3_stmt *stmt, int col) {
	const auto data = sqlite3_column_text(stmt, col);
	const auto size = sqlite3_column_bytes(stmt, col);
	if (!data || size <= 0) {
		return {};
	}
	return std::string(reinterpret_cast<const char*>(data), size);
}

[[nodiscard]] QString ReadQString(sqlite3_stmt *stmt, int col) {
	const auto text = ReadText(stmt, col);
	return QString::fromStdString(text);
}

[[nodiscard]] std::vector<char> ReadBlob(sqlite3_stmt *stmt, int col) {
	const auto data = sqlite3_column_blob(stmt, col);
	const auto size = sqlite3_column_bytes(stmt, col);
	if (!data || size <= 0) {
		return {};
	}
	const auto begin = static_cast<const char*>(data);
	return std::vector<char>(begin, begin + size);
}

[[nodiscard]] QString DatabaseFilePath() {
	return rootPath() + u"/archive.db"_q;
}

[[nodiscard]] bool ExecSql(sqlite3 *db, const char *sql) {
	char *error = nullptr;
	const auto rc = sqlite3_exec(db, sql, nullptr, nullptr, &error);
	if (rc != SQLITE_OK) {
		LOG(("AyuArchive: SQL error: %1")
			.arg(error ? QString::fromUtf8(error) : u"unknown"_q));
		sqlite3_free(error);
		return false;
	}
	return true;
}

[[nodiscard]] bool CreateSchema(sqlite3 *db) {
	const char *schemaSql = R"SQL(
		CREATE TABLE IF NOT EXISTS schema_version (
			id INTEGER PRIMARY KEY,
			version INTEGER NOT NULL
		);
		CREATE TABLE IF NOT EXISTS peers (
			user_id INTEGER NOT NULL,
			dialog_id INTEGER NOT NULL,
			peer_type INTEGER NOT NULL,
			title TEXT NOT NULL,
			username TEXT NOT NULL,
			updated_at INTEGER NOT NULL,
			PRIMARY KEY (user_id, dialog_id)
		);
		CREATE TABLE IF NOT EXISTS archived_messages (
			id INTEGER PRIMARY KEY AUTOINCREMENT,
			kind INTEGER NOT NULL,
			user_id INTEGER NOT NULL,
			dialog_id INTEGER NOT NULL,
			grouped_id INTEGER NOT NULL,
			peer_id INTEGER NOT NULL,
			from_id INTEGER NOT NULL,
			topic_id INTEGER NOT NULL,
			message_id INTEGER NOT NULL,
			date INTEGER NOT NULL,
			flags INTEGER NOT NULL,
			edit_date INTEGER NOT NULL,
			views INTEGER NOT NULL,
			post_author TEXT NOT NULL,
			entity_create_date INTEGER NOT NULL,
			text TEXT NOT NULL,
			text_entities BLOB NOT NULL,
			media_kind INTEGER NOT NULL,
			media_path TEXT NOT NULL,
			thumb_path TEXT NOT NULL,
			mime_type TEXT NOT NULL,
			file_name TEXT NOT NULL,
			media_width INTEGER NOT NULL,
			media_height INTEGER NOT NULL,
			media_duration INTEGER NOT NULL,
			media_size INTEGER NOT NULL,
			ttl_seconds INTEGER NOT NULL,
			is_view_once INTEGER NOT NULL,
			media_meta TEXT NOT NULL
		);
		CREATE INDEX IF NOT EXISTS idx_archive_deleted_lookup
			ON archived_messages (user_id, dialog_id, kind, topic_id, message_id);
		CREATE INDEX IF NOT EXISTS idx_archive_edited_lookup
			ON archived_messages (user_id, dialog_id, message_id, kind, id);
		CREATE INDEX IF NOT EXISTS idx_archive_dialog
			ON archived_messages (user_id, dialog_id);
		CREATE INDEX IF NOT EXISTS idx_archive_media_path
			ON archived_messages (media_path);
		CREATE INDEX IF NOT EXISTS idx_archive_thumb_path
			ON archived_messages (thumb_path);
		INSERT OR REPLACE INTO schema_version (id, version) VALUES (1, 1);
	)SQL";
	return ExecSql(db, schemaSql);
}

void CloseLocked(bool checkpoint) {
	if (!gDb) {
		gOpenedDbPath.clear();
		return;
	}
	if (checkpoint) {
		sqlite3_wal_checkpoint_v2(
			gDb,
			nullptr,
			SQLITE_CHECKPOINT_TRUNCATE,
			nullptr,
			nullptr);
	}
	sqlite3_close(gDb);
	gDb = nullptr;
	gOpenedDbPath.clear();
}

// Caller must hold gArchiveMutex.
sqlite3 *EnsureDatabaseLocked(bool createIfMissing) {
	const auto dbPath = DatabaseFilePath();
	if (gDb) {
		// If the user deleted the folder/file externally, reopen cleanly.
		if (gOpenedDbPath != dbPath || !QFile::exists(dbPath)) {
			CloseLocked(false);
		} else {
			return gDb;
		}
	}
	if (!createIfMissing && !QFile::exists(dbPath)) {
		return nullptr;
	}
	if (createIfMissing) {
		QDir().mkpath(rootPath());
	}
	const auto encoded = QFile::encodeName(dbPath);
	const auto flags = SQLITE_OPEN_READWRITE
		| (createIfMissing ? SQLITE_OPEN_CREATE : 0)
		| SQLITE_OPEN_FULLMUTEX;
	if (sqlite3_open_v2(encoded.constData(), &gDb, flags, nullptr) != SQLITE_OK) {
		LOG(("AyuArchive: Failed to open database at %1: %2")
			.arg(dbPath,
				gDb ? QString::fromUtf8(sqlite3_errmsg(gDb)) : u"null"_q));
		if (gDb) {
			sqlite3_close(gDb);
			gDb = nullptr;
		}
		gOpenedDbPath.clear();
		return nullptr;
	}
	gOpenedDbPath = dbPath;
	(void)ExecSql(gDb, "PRAGMA busy_timeout=5000;");
	(void)ExecSql(gDb, "PRAGMA journal_mode=WAL;");
	(void)ExecSql(gDb, "PRAGMA synchronous=NORMAL;");
	if (!CreateSchema(gDb)) {
		CloseLocked(false);
		return nullptr;
	}
	return gDb;
}

[[nodiscard]] ID SessionUserId(not_null<Main::Session*> session) {
	return ID(session->userId().bare & PeerId::kChatTypeMask);
}

[[nodiscard]] int PeerTypeForPeer(not_null<PeerData*> peer) {
	if (peer->asChannel()) {
		return 2;
	} else if (peer->asChat()) {
		return 1;
	}
	return 0;
}

[[nodiscard]] QString PeerUsernameForPeer(not_null<PeerData*> peer) {
	if (const auto user = peer->asUser()) {
		return user->username();
	} else if (const auto channel = peer->asChannel()) {
		return channel->username();
	}
	return {};
}

void UpsertPeerLocked(sqlite3 *db, ID userId, not_null<PeerData*> peer) {
	const auto dialogId = getDialogIdFromPeer(peer);
	Statement stmt(
		db,
		"INSERT INTO peers (user_id, dialog_id, peer_type, title, username, updated_at) "
		"VALUES (?1, ?2, ?3, ?4, ?5, ?6) "
		"ON CONFLICT(user_id, dialog_id) DO UPDATE SET "
		"peer_type = excluded.peer_type, "
		"title = excluded.title, "
		"username = excluded.username, "
		"updated_at = excluded.updated_at;");
	if (!stmt.valid()) {
		return;
	}
	sqlite3_bind_int64(stmt.get(), 1, userId);
	sqlite3_bind_int64(stmt.get(), 2, dialogId);
	sqlite3_bind_int(stmt.get(), 3, PeerTypeForPeer(peer));
	BindQString(stmt.get(), 4, peer->name());
	BindQString(stmt.get(), 5, PeerUsernameForPeer(peer));
	sqlite3_bind_int64(stmt.get(), 6, base::unixtime::now());
	sqlite3_step(stmt.get());
}

[[nodiscard]] std::string SerializeMetaJson(const MediaMeta &meta) {
	if (meta.kind == MediaKind::None) {
		return {};
	}
	auto j = nlohmann::json::object();
	j["kind"] = int(meta.kind);
	j["fileName"] = meta.fileName.toStdString();
	j["mimeType"] = meta.mimeType.toStdString();
	j["width"] = meta.width;
	j["height"] = meta.height;
	j["durationMs"] = meta.durationMs;
	j["size"] = meta.size;
	j["ttlSeconds"] = meta.ttlSeconds;
	j["isViewOnce"] = meta.isViewOnce;
	if (!meta.stickerAlt.isEmpty()) {
		j["stickerAlt"] = meta.stickerAlt.toStdString();
	}
	if (!meta.songTitle.isEmpty()) {
		j["songTitle"] = meta.songTitle.toStdString();
	}
	if (!meta.songPerformer.isEmpty()) {
		j["songPerformer"] = meta.songPerformer.toStdString();
	}
	if (!meta.waveform5bit.isEmpty()) {
		j["waveform"] = meta.waveform5bit.toBase64().toStdString();
	}
	return j.dump();
}

[[nodiscard]] MediaMeta DeserializeMetaJson(const std::string &jsonText) {
	auto meta = MediaMeta();
	if (jsonText.empty()) {
		return meta;
	}
	try {
		const auto j = nlohmann::json::parse(jsonText);
		meta.kind = static_cast<MediaKind>(j.value("kind", 0));
		meta.fileName = QString::fromStdString(j.value("fileName", std::string()));
		meta.mimeType = QString::fromStdString(j.value("mimeType", std::string()));
		meta.width = j.value("width", 0);
		meta.height = j.value("height", 0);
		meta.durationMs = j.value("durationMs", int64(0));
		meta.size = j.value("size", int64(0));
		meta.ttlSeconds = j.value("ttlSeconds", 0);
		meta.isViewOnce = j.value("isViewOnce", false);
		meta.stickerAlt = QString::fromStdString(j.value("stickerAlt", std::string()));
		meta.songTitle = QString::fromStdString(j.value("songTitle", std::string()));
		meta.songPerformer = QString::fromStdString(j.value("songPerformer", std::string()));
		const auto waveformB64 = j.value("waveform", std::string());
		if (!waveformB64.empty()) {
			meta.waveform5bit = QByteArray::fromBase64(
				QByteArray::fromStdString(waveformB64));
		}
	} catch (...) {
		LOG(("AyuArchive: Failed to parse media_meta JSON"));
	}
	return meta;
}

[[nodiscard]] AyuMessageBase ReadMessageRow(sqlite3_stmt *stmt) {
	auto msg = AyuMessageBase();
	msg.fakeId = sqlite3_column_int64(stmt, 0);
	msg.userId = sqlite3_column_int64(stmt, 1);
	msg.dialogId = sqlite3_column_int64(stmt, 2);
	msg.groupedId = sqlite3_column_int64(stmt, 3);
	msg.peerId = sqlite3_column_int64(stmt, 4);
	msg.fromId = sqlite3_column_int64(stmt, 5);
	msg.topicId = sqlite3_column_int64(stmt, 6);
	msg.messageId = sqlite3_column_int(stmt, 7);
	msg.date = sqlite3_column_int(stmt, 8);
	msg.flags = sqlite3_column_int(stmt, 9);
	msg.editDate = sqlite3_column_int(stmt, 10);
	msg.views = sqlite3_column_int(stmt, 11);
	msg.postAuthor = ReadText(stmt, 12);
	msg.entityCreateDate = sqlite3_column_int(stmt, 13);
	msg.text = ReadText(stmt, 14);
	msg.textEntities = ReadBlob(stmt, 15);
	msg.documentType = sqlite3_column_int(stmt, 16);
	msg.mediaPath = ReadText(stmt, 17);
	msg.hqThumbPath = ReadText(stmt, 18);
	msg.mimeType = ReadText(stmt, 19);
	const auto metaJson = ReadText(stmt, 20);
	if (!metaJson.empty()) {
		msg.documentSerialized.assign(metaJson.begin(), metaJson.end());
	}
	return msg;
}

[[nodiscard]] int64 DirectorySizeBytes(const QString &path) {
	if (!QFileInfo::exists(path)) {
		return 0;
	}
	auto total = int64(0);
	auto it = QDirIterator(
		path,
		QDir::Files | QDir::NoSymLinks,
		QDirIterator::Subdirectories);
	while (it.hasNext()) {
		it.next();
		const auto info = it.fileInfo();
		if (!info.fileName().endsWith(u".part"_q)) {
			total += info.size();
		}
	}
	return total;
}

void RemoveUnreferencedFilesLocked(
		sqlite3 *db,
		const std::vector<QString> &paths) {
	for (const auto &rel : paths) {
		if (rel.isEmpty()) {
			continue;
		}
		Statement check(
			db,
			"SELECT 1 FROM archived_messages "
			"WHERE media_path = ?1 OR thumb_path = ?1 LIMIT 1;");
		if (!check.valid()) {
			continue;
		}
		BindQString(check.get(), 1, rel);
		if (sqlite3_step(check.get()) == SQLITE_ROW) {
			continue;
		}
		const auto abs = absolutePath(rel);
		if (!abs.isEmpty() && QFile::exists(abs)) {
			QFile::remove(abs);
		}
	}
}

void PruneEmptyPeerLocked(sqlite3 *db, ID userId, ID dialogId) {
	Statement check(
		db,
		"SELECT 1 FROM archived_messages "
		"WHERE user_id = ?1 AND dialog_id = ?2 LIMIT 1;");
	if (!check.valid()) {
		return;
	}
	sqlite3_bind_int64(check.get(), 1, userId);
	sqlite3_bind_int64(check.get(), 2, dialogId);
	if (sqlite3_step(check.get()) == SQLITE_ROW) {
		return;
	}
	Statement delPeer(
		db,
		"DELETE FROM peers WHERE user_id = ?1 AND dialog_id = ?2;");
	if (delPeer.valid()) {
		sqlite3_bind_int64(delPeer.get(), 1, userId);
		sqlite3_bind_int64(delPeer.get(), 2, dialogId);
		sqlite3_step(delPeer.get());
	}
	const auto dir = mediaDirectory(userId, dialogId);
	if (QDir(dir).exists()) {
		QDir(dir).removeRecursively();
	}
	const auto accountDir = rootPath()
		+ u"/media/"_q
		+ QString::number(userId);
	QDir(accountDir).rmdir(QString::number(dialogId));
	QDir(rootPath() + u"/media"_q).rmdir(QString::number(userId));
}

[[nodiscard]] ID InsertRowLocked(
		sqlite3 *db,
		EntryKind kind,
		not_null<HistoryItem*> item,
		const MediaMeta &meta) {
	const auto peer = item->history()->peer;
	const auto userId = SessionUserId(&item->history()->session());
	const auto dialogId = getDialogIdFromPeer(peer);
	const auto topicId = item->topic() ? item->topicRootId().bare : ID(0);
	const auto editDate = [&] {
		if (const auto edited = item->Get<HistoryMessageEdited>()) {
			return int(edited->date);
		}
		return int(base::unixtime::now());
	}();
	const auto postAuthor = [&] {
		if (const auto signedInfo = item->Get<HistoryMessageSigned>()) {
			return signedInfo->author.toStdString();
		}
		return std::string();
	}();
	const auto serializedText = AyuMapper::serializeTextWithEntities(item);
	const auto metaJson = SerializeMetaJson(meta);

	Statement stmt(
		db,
		"INSERT INTO archived_messages ("
		"kind, user_id, dialog_id, grouped_id, peer_id, from_id, topic_id, "
		"message_id, date, flags, edit_date, views, post_author, "
		"entity_create_date, text, text_entities, media_kind, media_path, "
		"thumb_path, mime_type, file_name, media_width, media_height, "
		"media_duration, media_size, ttl_seconds, is_view_once, media_meta"
		") VALUES ("
		"?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, "
		"?15, ?16, ?17, '', '', ?18, ?19, ?20, ?21, ?22, ?23, ?24, ?25, ?26);");
	if (!stmt.valid()) {
		return 0;
	}

	sqlite3_bind_int(stmt.get(), 1, int(kind));
	sqlite3_bind_int64(stmt.get(), 2, userId);
	sqlite3_bind_int64(stmt.get(), 3, dialogId);
	sqlite3_bind_int64(stmt.get(), 4, item->groupId().raw());
	sqlite3_bind_int64(stmt.get(), 5, peer->id.value & PeerId::kChatTypeMask);
	sqlite3_bind_int64(
		stmt.get(),
		6,
		item->from()->id.value & PeerId::kChatTypeMask);
	sqlite3_bind_int64(stmt.get(), 7, topicId);
	sqlite3_bind_int(stmt.get(), 8, item->id.bare);
	sqlite3_bind_int(stmt.get(), 9, item->date());
	sqlite3_bind_int(stmt.get(), 10, AyuMapper::mapItemFlagsToMTPFlags(item));
	sqlite3_bind_int(stmt.get(), 11, editDate);
	sqlite3_bind_int(stmt.get(), 12, item->viewsCount());
	BindText(stmt.get(), 13, postAuthor);
	sqlite3_bind_int(stmt.get(), 14, base::unixtime::now());
	BindText(stmt.get(), 15, serializedText.first);
	BindBlob(stmt.get(), 16, serializedText.second);
	sqlite3_bind_int(stmt.get(), 17, int(meta.kind));
	BindQString(stmt.get(), 18, meta.mimeType);
	BindQString(stmt.get(), 19, meta.fileName);
	sqlite3_bind_int(stmt.get(), 20, meta.width);
	sqlite3_bind_int(stmt.get(), 21, meta.height);
	sqlite3_bind_int64(stmt.get(), 22, meta.durationMs);
	sqlite3_bind_int64(stmt.get(), 23, meta.size);
	sqlite3_bind_int(stmt.get(), 24, meta.ttlSeconds);
	sqlite3_bind_int(stmt.get(), 25, meta.isViewOnce ? 1 : 0);
	BindText(stmt.get(), 26, metaJson);

	if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
		LOG(("AyuArchive: Failed to insert archived message: %1")
			.arg(QString::fromUtf8(sqlite3_errmsg(db))));
		return 0;
	}
	return sqlite3_last_insert_rowid(db);
}

[[nodiscard]] std::string EscapeLikePattern(const std::string &query) {
	auto escaped = std::string();
	escaped.reserve(query.size() + 2);
	escaped += '%';
	for (const auto c : query) {
		if (c == '%' || c == '_' || c == '\\') {
			escaped += '\\';
		}
		escaped += c;
	}
	escaped += '%';
	return escaped;
}

[[nodiscard]] std::pair<PhotoId, DocumentId> MediaIdsFromMtp(
		const MTPMessageMedia *media) {
	if (!media) {
		return {};
	}
	return media->match([](const MTPDmessageMediaPhoto &data)
			-> std::pair<PhotoId, DocumentId> {
		if (const auto photo = data.vphoto()) {
			return {
				photo->match([](const auto &p) { return PhotoId(p.vid().v); }),
				DocumentId(0),
			};
		}
		return {};
	}, [](const MTPDmessageMediaDocument &data)
			-> std::pair<PhotoId, DocumentId> {
		if (const auto doc = data.vdocument()) {
			return {
				PhotoId(0),
				doc->match([](const auto &d) { return DocumentId(d.vid().v); }),
			};
		}
		return {};
	}, [](const auto &) -> std::pair<PhotoId, DocumentId> {
		return {};
	});
}

[[nodiscard]] bool HasItemMediaChanged(
		not_null<HistoryItem*> existing,
		const HistoryMessageEdition &edit) {
	if (!edit.mtpMedia) {
		return false;
	}
	const auto media = existing->media();
	const auto existingPhotoId = (media && media->photo())
		? media->photo()->id
		: PhotoId(0);
	const auto existingDocId = (media && media->document())
		? media->document()->id
		: DocumentId(0);
	const auto [newPhotoId, newDocId] = MediaIdsFromMtp(edit.mtpMedia);
	return (existingPhotoId != newPhotoId) || (existingDocId != newDocId);
}

} // namespace

void initialize() {
	gSyntheticIdEpoch.store(
		uint64(std::max(1, int(base::unixtime::now()))));
	std::lock_guard lock(gArchiveMutex);
	if (!gQuitConnected) {
		if (const auto app = QCoreApplication::instance()) {
			QObject::connect(app, &QCoreApplication::aboutToQuit, [] {
				shutdown();
			});
			gQuitConnected = true;
		}
	}
}

void shutdown() {
	AyuArchiveMedia::cancelAll();
	std::lock_guard lock(gArchiveMutex);
	CloseLocked(true);
}

QString rootPath() {
	return cWorkingDir() + u"AyuGram Archive"_q;
}

QString absolutePath(const QString &relativePath) {
	if (relativePath.isEmpty()) {
		return {};
	}
	if (QFileInfo(relativePath).isAbsolute()) {
		return relativePath;
	}
	return rootPath() + u'/' + relativePath;
}

QString mediaDirectory(ID userId, ID dialogId) {
	return rootPath()
		+ u"/media/"_q
		+ QString::number(userId)
		+ u'/'
		+ QString::number(dialogId);
}

QString relativeMediaPath(
		ID userId,
		ID dialogId,
		const QString &fileName) {
	return u"media/"_q
		+ QString::number(userId)
		+ u'/'
		+ QString::number(dialogId)
		+ u'/'
		+ fileName;
}

uint64 generation() {
	return gGeneration.load();
}

uint64 syntheticMediaId(ID recordId) {
	const auto epoch = gSyntheticIdEpoch.load();
	return (uint64(0x5A7B0000ULL) << 32)
		^ ((epoch & 0xFFFFULL) << 32)
		^ (uint64(recordId) & 0xFFFFFFFFULL);
}

rpl::producer<> changes() {
	return ChangesStream().events();
}

std::vector<char> SerializeMediaMeta(const MediaMeta &meta) {
	const auto json = SerializeMetaJson(meta);
	return std::vector<char>(json.begin(), json.end());
}

MediaMeta DeserializeMediaMeta(const std::vector<char> &data) {
	if (data.empty()) {
		return {};
	}
	return DeserializeMetaJson(std::string(data.begin(), data.end()));
}

MediaMeta ExtractMediaMeta(not_null<HistoryItem*> item) {
	auto meta = MediaMeta();
	const auto media = item->media();
	if (!media) {
		return meta;
	}
	meta.ttlSeconds = int(media->ttlSeconds());
	meta.isViewOnce = media->ttlSecondsSingleView();
	if (const auto photo = media->photo()) {
		meta.kind = MediaKind::Photo;
		meta.mimeType = u"image/jpeg"_q;
		const auto &loc = photo->location(Data::PhotoSize::Large);
		meta.width = loc.width();
		meta.height = loc.height();
		meta.size = photo->imageByteSize(Data::PhotoSize::Large);
		return meta;
	}
	if (const auto document = media->document()) {
		meta.fileName = document->filename();
		meta.mimeType = document->mimeString();
		meta.width = document->dimensions.width();
		meta.height = document->dimensions.height();
		meta.durationMs = document->hasDuration() ? document->duration() : 0;
		meta.size = document->size;
		if (const auto sticker = document->sticker()) {
			meta.kind = MediaKind::Sticker;
			meta.stickerAlt = sticker->alt;
		} else if (document->isVideoMessage()) {
			meta.kind = MediaKind::VideoNote;
		} else if (document->isVoiceMessage()) {
			meta.kind = MediaKind::Voice;
			if (const auto voice = document->voice()) {
				meta.waveform5bit = documentWaveformEncode5bit(voice->waveform);
			}
		} else if (document->isAnimation()) {
			meta.kind = MediaKind::Animation;
		} else if (document->isVideoFile()) {
			meta.kind = MediaKind::Video;
		} else if (const auto song = document->song()) {
			meta.kind = MediaKind::Audio;
			meta.songTitle = song->title;
			meta.songPerformer = song->performer;
		} else if (document->isAudioFile()) {
			meta.kind = MediaKind::Audio;
		} else {
			meta.kind = MediaKind::Document;
		}
		return meta;
	}
	return meta;
}

bool shouldSaveEdit(
		not_null<HistoryItem*> existing,
		const HistoryMessageEdition &edit) {
	const auto &msg = existing->originalText();
	const auto media = existing->media();
	const auto hasExistingMedia = media
		&& (media->photo() || media->document());
	if (msg.empty() && !hasExistingMedia) {
		return false;
	}
	const auto textChanged = edit.richPage
		? (Iv::FlattenRichPageSummary(edit.richPage) != msg)
		: (edit.textWithEntities != msg);
	if (textChanged) {
		return true;
	}
	return HasItemMediaChanged(existing, edit);
}

[[nodiscard]] int64 ArchiveStorageBytes() {
	auto total = DirectorySizeBytes(rootPath() + u"/media"_q);
	for (const auto &suffix : { u""_q, u"-wal"_q, u"-shm"_q }) {
		const auto path = DatabaseFilePath() + suffix;
		const auto info = QFileInfo(path);
		if (info.exists() && info.isFile()) {
			total += info.size();
		}
	}
	return total;
}

bool isPeerArchiveAllowed(not_null<PeerData*> peer) {
	const auto &settings = AyuSettings::getInstance();
	if (peer->asUser()) {
		return settings.archivePrivateChats();
	}
	if (const auto channel = peer->asChannel()) {
		return channel->isMegagroup()
			? settings.archiveGroups()
			: settings.archiveChannels();
	}
	return settings.archiveGroups();
}

void archiveDeletedMessage(not_null<HistoryItem*> item) {
	if (!isMessageSavable(item)
		|| !isPeerArchiveAllowed(item->history()->peer)) {
		return;
	}
	const auto meta = ExtractMediaMeta(item);
	const auto text = item->originalText().text;
	if (text.isEmpty() && meta.kind == MediaKind::None) {
		return;
	}

	const auto peer = item->history()->peer;
	const auto userId = SessionUserId(&item->history()->session());
	const auto dialogId = getDialogIdFromPeer(peer);
	const auto msgId = item->id.bare;

	auto recordId = ID(0);
	auto needCapture = false;
	auto gen = uint64(0);
	auto forceCloud = (meta.ttlSeconds > 0 || meta.isViewOnce);

	{
		std::lock_guard lock(gArchiveMutex);
		const auto db = EnsureDatabaseLocked(true);
		if (!db) {
			return;
		}
		UpsertPeerLocked(db, userId, peer);
		gen = gGeneration.load();

		Statement find(
			db,
			"SELECT id, media_path FROM archived_messages "
			"WHERE user_id = ?1 AND dialog_id = ?2 AND message_id = ?3 "
			"AND kind IN (0, 1) ORDER BY (media_path != '') DESC, (thumb_path != '') DESC, kind DESC LIMIT 1;");
		if (find.valid()) {
			sqlite3_bind_int64(find.get(), 1, userId);
			sqlite3_bind_int64(find.get(), 2, dialogId);
			sqlite3_bind_int(find.get(), 3, msgId);
			if (sqlite3_step(find.get()) == SQLITE_ROW) {
				recordId = sqlite3_column_int64(find.get(), 0);
				const auto existingPath = ReadText(find.get(), 1);
				needCapture = existingPath.empty() && (meta.kind != MediaKind::None);

				const auto serializedText = AyuMapper::serializeTextWithEntities(item);
				Statement upd(
					db,
					"UPDATE archived_messages SET "
					"entity_create_date = ?1, text = ?2, text_entities = ?3, "
					"flags = ?4 WHERE id = ?5;");
				if (upd.valid()) {
					sqlite3_bind_int(upd.get(), 1, base::unixtime::now());
					BindText(upd.get(), 2, serializedText.first);
					BindBlob(upd.get(), 3, serializedText.second);
					sqlite3_bind_int(
						upd.get(),
						4,
						AyuMapper::mapItemFlagsToMTPFlags(item));
					sqlite3_bind_int64(upd.get(), 5, recordId);
					sqlite3_step(upd.get());
				}
			}
		}

		if (!recordId) {
			const auto kind = (meta.ttlSeconds > 0 || meta.isViewOnce)
				? EntryKind::ViewOnce
				: EntryKind::Deleted;
			recordId = InsertRowLocked(db, kind, item, meta);
			needCapture = (recordId > 0) && (meta.kind != MediaKind::None);
		}
	}

	if (needCapture && recordId > 0) {
		AyuArchiveMedia::captureItemMedia(recordId, gen, item, forceCloud);
	}
	NotifyChanges();
}

void archiveTtlMedia(not_null<HistoryItem*> item) {
	if (!isMessageSavable(item)
		|| !AyuSettings::getInstance().archiveViewOnceMedia()
		|| !isPeerArchiveAllowed(item->history()->peer)) {
		return;
	}
	const auto media = item->media();
	if (!media || media->ttlSeconds() <= 0) {
		return;
	}
	if (!media->photo() && !media->document()) {
		return;
	}

	const auto meta = ExtractMediaMeta(item);
	if (meta.kind == MediaKind::None) {
		return;
	}

	const auto peer = item->history()->peer;
	const auto userId = SessionUserId(&item->history()->session());
	const auto dialogId = getDialogIdFromPeer(peer);
	const auto msgId = item->id.bare;

	auto recordId = ID(0);
	auto inserted = false;
	auto needCapture = false;
	auto gen = uint64(0);

	{
		std::lock_guard lock(gArchiveMutex);
		const auto db = EnsureDatabaseLocked(true);
		if (!db) {
			return;
		}
		gen = gGeneration.load();

		Statement find(
			db,
			"SELECT id, media_path FROM archived_messages "
			"WHERE user_id = ?1 AND dialog_id = ?2 AND message_id = ?3 "
			"AND kind = 1 LIMIT 1;");
		if (find.valid()) {
			sqlite3_bind_int64(find.get(), 1, userId);
			sqlite3_bind_int64(find.get(), 2, dialogId);
			sqlite3_bind_int(find.get(), 3, msgId);
			if (sqlite3_step(find.get()) == SQLITE_ROW) {
				recordId = sqlite3_column_int64(find.get(), 0);
				const auto existingPath = ReadText(find.get(), 1);
				needCapture = existingPath.empty();
			}
		}

		if (!recordId) {
			UpsertPeerLocked(db, userId, peer);
			recordId = InsertRowLocked(db, EntryKind::ViewOnce, item, meta);
			inserted = (recordId > 0);
			needCapture = inserted;
		}
	}

	if (needCapture && recordId > 0) {
		AyuArchiveMedia::captureItemMedia(recordId, gen, item, true);
	}
	if (inserted) {
		NotifyChanges();
	}
}

void archiveEditedMessage(not_null<HistoryItem*> item) {
	if (!isPeerArchiveAllowed(item->history()->peer)) {
		return;
	}
	const auto meta = ExtractMediaMeta(item);
	const auto text = item->originalText().text;
	if (text.isEmpty() && meta.kind == MediaKind::None) {
		return;
	}

	const auto peer = item->history()->peer;
	const auto userId = SessionUserId(&item->history()->session());
	auto recordId = ID(0);
	auto gen = uint64(0);

	{
		std::lock_guard lock(gArchiveMutex);
		const auto db = EnsureDatabaseLocked(true);
		if (!db) {
			return;
		}
		UpsertPeerLocked(db, userId, peer);
		gen = gGeneration.load();
		recordId = InsertRowLocked(db, EntryKind::Edited, item, meta);
	}

	if (recordId > 0 && meta.kind != MediaKind::None) {
		AyuArchiveMedia::captureItemMedia(recordId, gen, item, false);
	}
	NotifyChanges();
}

void updateMediaPaths(
		ID recordId,
		uint64 expectedGeneration,
		const QString &mediaRelPath,
		int64 mediaSize,
		const QString &thumbRelPath) {
	auto deleteMedia = false;
	auto deleteThumb = false;
	auto updated = false;

	{
		std::lock_guard lock(gArchiveMutex);
		if (expectedGeneration != gGeneration.load()) {
			deleteMedia = !mediaRelPath.isEmpty();
			deleteThumb = !thumbRelPath.isEmpty();
		} else if (const auto db = EnsureDatabaseLocked(false)) {
			Statement exists(
				db,
				"SELECT media_path, thumb_path FROM archived_messages "
				"WHERE id = ?1 LIMIT 1;");
			if (exists.valid()) {
				sqlite3_bind_int64(exists.get(), 1, recordId);
				if (sqlite3_step(exists.get()) == SQLITE_ROW) {
					const auto currentMedia = ReadQString(exists.get(), 0);
					const auto currentThumb = ReadQString(exists.get(), 1);
					const auto finalMedia = !mediaRelPath.isEmpty()
						? mediaRelPath
						: currentMedia;
					const auto finalThumb = !thumbRelPath.isEmpty()
						? thumbRelPath
						: currentThumb;

					Statement upd(
						db,
						"UPDATE archived_messages SET "
						"media_path = ?1, thumb_path = ?2, "
						"media_size = CASE WHEN ?3 > 0 THEN ?3 ELSE media_size END "
						"WHERE id = ?4;");
					if (upd.valid()) {
						BindQString(upd.get(), 1, finalMedia);
						BindQString(upd.get(), 2, finalThumb);
						sqlite3_bind_int64(
							upd.get(),
							3,
							!mediaRelPath.isEmpty() ? mediaSize : 0);
						sqlite3_bind_int64(upd.get(), 4, recordId);
						updated = (sqlite3_step(upd.get()) == SQLITE_DONE);
					}
					if (!mediaRelPath.isEmpty()
						&& !currentMedia.isEmpty()
						&& currentMedia != mediaRelPath) {
						deleteMedia = true;
					}
				} else {
					deleteMedia = !mediaRelPath.isEmpty();
					deleteThumb = !thumbRelPath.isEmpty();
				}
			}
		} else {
			deleteMedia = !mediaRelPath.isEmpty();
			deleteThumb = !thumbRelPath.isEmpty();
		}
	}

	if (deleteMedia) {
		QFile::remove(absolutePath(mediaRelPath));
	}
	if (deleteThumb) {
		QFile::remove(absolutePath(thumbRelPath));
	}
	if (updated) {
		NotifyChanges();
	}
}

std::vector<AyuMessageBase> getDeletedMessages(
		ID userId,
		ID dialogId,
		ID topicId,
		ID minId,
		ID maxId,
		int totalLimit,
		const std::string &searchQuery) {
	std::lock_guard lock(gArchiveMutex);
	const auto db = EnsureDatabaseLocked(false);
	if (!db) {
		return {};
	}
	const auto hasQuery = !searchQuery.empty();
	const auto sql = hasQuery
		? "SELECT id, user_id, dialog_id, grouped_id, peer_id, from_id, "
		  "topic_id, message_id, date, flags, edit_date, views, post_author, "
		  "entity_create_date, text, text_entities, media_kind, media_path, "
		  "thumb_path, mime_type, media_meta FROM archived_messages "
		  "WHERE user_id = ?1 AND dialog_id = ?2 AND kind IN (0, 1) "
		  "AND (topic_id = ?3 OR ?3 = 0) "
		  "AND (message_id > ?4 OR ?4 = 0) "
		  "AND (message_id < ?5 OR ?5 = 0) "
		  "AND (text LIKE ?6 ESCAPE '\\' OR file_name LIKE ?6 ESCAPE '\\') "
		  "ORDER BY message_id DESC LIMIT ?7;"
		: "SELECT id, user_id, dialog_id, grouped_id, peer_id, from_id, "
		  "topic_id, message_id, date, flags, edit_date, views, post_author, "
		  "entity_create_date, text, text_entities, media_kind, media_path, "
		  "thumb_path, mime_type, media_meta FROM archived_messages "
		  "WHERE user_id = ?1 AND dialog_id = ?2 AND kind IN (0, 1) "
		  "AND (topic_id = ?3 OR ?3 = 0) "
		  "AND (message_id > ?4 OR ?4 = 0) "
		  "AND (message_id < ?5 OR ?5 = 0) "
		  "ORDER BY message_id DESC LIMIT ?6;";
	Statement stmt(db, sql);
	if (!stmt.valid()) {
		return {};
	}
	sqlite3_bind_int64(stmt.get(), 1, userId);
	sqlite3_bind_int64(stmt.get(), 2, dialogId);
	sqlite3_bind_int64(stmt.get(), 3, topicId);
	sqlite3_bind_int64(stmt.get(), 4, minId);
	sqlite3_bind_int64(stmt.get(), 5, maxId);
	if (hasQuery) {
		BindText(stmt.get(), 6, EscapeLikePattern(searchQuery));
		sqlite3_bind_int(stmt.get(), 7, totalLimit);
	} else {
		sqlite3_bind_int(stmt.get(), 6, totalLimit);
	}

	auto result = std::vector<AyuMessageBase>();
	while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
		result.push_back(ReadMessageRow(stmt.get()));
	}
	return result;
}

std::vector<AyuMessageBase> getDeletedMessagesInRange(
		ID userId,
		ID dialogId,
		ID minMsgId,
		ID maxMsgId,
		ID topicId) {
	std::lock_guard lock(gArchiveMutex);
	const auto db = EnsureDatabaseLocked(false);
	if (!db) {
		return {};
	}
	Statement stmt(
		db,
		"SELECT id, user_id, dialog_id, grouped_id, peer_id, from_id, "
		"topic_id, message_id, date, flags, edit_date, views, post_author, "
		"entity_create_date, text, text_entities, media_kind, media_path, "
		"thumb_path, mime_type, media_meta FROM archived_messages "
		"WHERE user_id = ?1 AND dialog_id = ?2 AND kind IN (0, 1) "
		"AND (topic_id = ?5 OR ?5 = 0) "
		"AND message_id >= ?3 AND (message_id <= ?4 OR ?4 = 0) "
		"ORDER BY message_id ASC, (media_path != '') DESC, (thumb_path != '') DESC, kind DESC;");
	if (!stmt.valid()) {
		return {};
	}
	sqlite3_bind_int64(stmt.get(), 1, userId);
	sqlite3_bind_int64(stmt.get(), 2, dialogId);
	sqlite3_bind_int64(stmt.get(), 3, minMsgId);
	sqlite3_bind_int64(stmt.get(), 4, maxMsgId);
	sqlite3_bind_int64(stmt.get(), 5, topicId);

	auto result = std::vector<AyuMessageBase>();
	while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
		result.push_back(ReadMessageRow(stmt.get()));
	}
	return result;
}

int countDeletedMessages(
		ID userId,
		ID dialogId,
		ID topicId) {
	std::lock_guard lock(gArchiveMutex);
	const auto db = EnsureDatabaseLocked(false);
	if (!db) {
		return 0;
	}
	Statement stmt(
		db,
		"SELECT COUNT(DISTINCT message_id) FROM archived_messages "
		"WHERE user_id = ?1 AND dialog_id = ?2 AND kind IN (0, 1) "
		"AND (topic_id = ?3 OR ?3 = 0);");
	if (!stmt.valid()) {
		return 0;
	}
	sqlite3_bind_int64(stmt.get(), 1, userId);
	sqlite3_bind_int64(stmt.get(), 2, dialogId);
	sqlite3_bind_int64(stmt.get(), 3, topicId);
	return (sqlite3_step(stmt.get()) == SQLITE_ROW)
		? sqlite3_column_int(stmt.get(), 0)
		: 0;
}

std::optional<AyuMessageBase> getArchivedMessage(
		ID userId,
		ID dialogId,
		ID messageId) {
	std::lock_guard lock(gArchiveMutex);
	const auto db = EnsureDatabaseLocked(false);
	if (!db) {
		return std::nullopt;
	}
	Statement stmt(
		db,
		"SELECT id, user_id, dialog_id, grouped_id, peer_id, from_id, "
		"topic_id, message_id, date, flags, edit_date, views, post_author, "
		"entity_create_date, text, text_entities, media_kind, media_path, "
		"thumb_path, mime_type, media_meta FROM archived_messages "
		"WHERE user_id = ?1 AND dialog_id = ?2 AND message_id = ?3 "
		"AND kind IN (0, 1) ORDER BY (media_path != '') DESC, (thumb_path != '') DESC, kind DESC LIMIT 1;");
	if (!stmt.valid()) {
		return std::nullopt;
	}
	sqlite3_bind_int64(stmt.get(), 1, userId);
	sqlite3_bind_int64(stmt.get(), 2, dialogId);
	sqlite3_bind_int64(stmt.get(), 3, messageId);
	if (sqlite3_step(stmt.get()) == SQLITE_ROW) {
		return ReadMessageRow(stmt.get());
	}
	return std::nullopt;
}

QString getArchivedMediaAbsolutePath(
		ID userId,
		ID dialogId,
		ID messageId) {
	auto mediaRel = QString();
	auto thumbRel = QString();
	{
		std::lock_guard lock(gArchiveMutex);
		const auto db = EnsureDatabaseLocked(false);
		if (!db) {
			return {};
		}
		Statement stmt(
			db,
			"SELECT media_path, thumb_path FROM archived_messages "
			"WHERE user_id = ?1 AND dialog_id = ?2 AND message_id = ?3 "
			"AND kind IN (0, 1) ORDER BY (media_path != '') DESC, (thumb_path != '') DESC, kind DESC LIMIT 1;");
		if (!stmt.valid()) {
			return {};
		}
		sqlite3_bind_int64(stmt.get(), 1, userId);
		sqlite3_bind_int64(stmt.get(), 2, dialogId);
		sqlite3_bind_int64(stmt.get(), 3, messageId);
		if (sqlite3_step(stmt.get()) == SQLITE_ROW) {
			mediaRel = ReadQString(stmt.get(), 0);
			thumbRel = ReadQString(stmt.get(), 1);
		}
	}
	const auto mediaAbs = absolutePath(mediaRel);
	if (!mediaAbs.isEmpty() && QFileInfo::exists(mediaAbs)) {
		return mediaAbs;
	}
	const auto thumbAbs = absolutePath(thumbRel);
	if (!thumbAbs.isEmpty() && QFileInfo::exists(thumbAbs)) {
		return thumbAbs;
	}
	return {};
}

QString getArchivedMediaAbsolutePathByFakeId(ID fakeId) {
	auto mediaRel = QString();
	auto thumbRel = QString();
	{
		std::lock_guard lock(gArchiveMutex);
		const auto db = EnsureDatabaseLocked(false);
		if (!db) {
			return {};
		}
		Statement stmt(
			db,
			"SELECT media_path, thumb_path FROM archived_messages "
			"WHERE id = ?1 LIMIT 1;");
		if (!stmt.valid()) {
			return {};
		}
		sqlite3_bind_int64(stmt.get(), 1, fakeId);
		if (sqlite3_step(stmt.get()) == SQLITE_ROW) {
			mediaRel = ReadQString(stmt.get(), 0);
			thumbRel = ReadQString(stmt.get(), 1);
		}
	}
	const auto mediaAbs = absolutePath(mediaRel);
	if (!mediaAbs.isEmpty() && QFileInfo::exists(mediaAbs)) {
		return mediaAbs;
	}
	const auto thumbAbs = absolutePath(thumbRel);
	if (!thumbAbs.isEmpty() && QFileInfo::exists(thumbAbs)) {
		return thumbAbs;
	}
	return {};
}

std::vector<AyuMessageBase> getEditedMessages(
		ID userId,
		ID dialogId,
		ID messageId,
		ID minId,
		ID maxId,
		int totalLimit) {
	std::lock_guard lock(gArchiveMutex);
	const auto db = EnsureDatabaseLocked(false);
	if (!db) {
		return {};
	}
	Statement stmt(
		db,
		"SELECT id, user_id, dialog_id, grouped_id, peer_id, from_id, "
		"topic_id, message_id, date, flags, edit_date, views, post_author, "
		"entity_create_date, text, text_entities, media_kind, media_path, "
		"thumb_path, mime_type, media_meta FROM archived_messages "
		"WHERE user_id = ?1 AND dialog_id = ?2 AND message_id = ?3 "
		"AND kind = 2 "
		"AND (id > ?4 OR ?4 = 0) "
		"AND (id < ?5 OR ?5 = 0) "
		"ORDER BY id DESC LIMIT ?6;");
	if (!stmt.valid()) {
		return {};
	}
	sqlite3_bind_int64(stmt.get(), 1, userId);
	sqlite3_bind_int64(stmt.get(), 2, dialogId);
	sqlite3_bind_int64(stmt.get(), 3, messageId);
	sqlite3_bind_int64(stmt.get(), 4, minId);
	sqlite3_bind_int64(stmt.get(), 5, maxId);
	sqlite3_bind_int(stmt.get(), 6, totalLimit);

	auto result = std::vector<AyuMessageBase>();
	while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
		result.push_back(ReadMessageRow(stmt.get()));
	}
	return result;
}

std::vector<ChatEditRecord> getChatEditedMessages(
		ID userId,
		ID dialogId,
		ID topicId,
		ID minId,
		ID maxId,
		int totalLimit,
		const std::string &searchQuery) {
	std::lock_guard lock(gArchiveMutex);
	const auto db = EnsureDatabaseLocked(false);
	if (!db) {
		return {};
	}
	const auto hasQuery = !searchQuery.empty();
	const auto sql = hasQuery
		? "SELECT m.id, m.user_id, m.dialog_id, m.grouped_id, m.peer_id, "
		  "m.from_id, m.topic_id, m.message_id, m.date, m.flags, m.edit_date, "
		  "m.views, m.post_author, m.entity_create_date, m.text, "
		  "m.text_entities, m.media_kind, m.media_path, m.thumb_path, "
		  "m.mime_type, m.media_meta, "
		  "(SELECT n.text FROM archived_messages n "
		  " WHERE n.user_id = m.user_id AND n.dialog_id = m.dialog_id "
		  " AND n.message_id = m.message_id AND n.kind = 2 AND n.id > m.id "
		  " ORDER BY n.id ASC LIMIT 1), "
		  "(SELECT d.text FROM archived_messages d "
		  " WHERE d.user_id = m.user_id AND d.dialog_id = m.dialog_id "
		  " AND d.message_id = m.message_id AND d.kind IN (0, 1) "
		  " ORDER BY d.id DESC LIMIT 1) "
		  "FROM archived_messages m "
		  "WHERE m.user_id = ?1 AND m.dialog_id = ?2 AND m.kind = 2 "
		  "AND (m.topic_id = ?3 OR ?3 = 0) "
		  "AND (m.id > ?4 OR ?4 = 0) "
		  "AND (m.id < ?5 OR ?5 = 0) "
		  "AND (m.text LIKE ?6 ESCAPE '\\' OR m.file_name LIKE ?6 ESCAPE '\\') "
		  "ORDER BY m.id DESC LIMIT ?7;"
		: "SELECT m.id, m.user_id, m.dialog_id, m.grouped_id, m.peer_id, "
		  "m.from_id, m.topic_id, m.message_id, m.date, m.flags, m.edit_date, "
		  "m.views, m.post_author, m.entity_create_date, m.text, "
		  "m.text_entities, m.media_kind, m.media_path, m.thumb_path, "
		  "m.mime_type, m.media_meta, "
		  "(SELECT n.text FROM archived_messages n "
		  " WHERE n.user_id = m.user_id AND n.dialog_id = m.dialog_id "
		  " AND n.message_id = m.message_id AND n.kind = 2 AND n.id > m.id "
		  " ORDER BY n.id ASC LIMIT 1), "
		  "(SELECT d.text FROM archived_messages d "
		  " WHERE d.user_id = m.user_id AND d.dialog_id = m.dialog_id "
		  " AND d.message_id = m.message_id AND d.kind IN (0, 1) "
		  " ORDER BY d.id DESC LIMIT 1) "
		  "FROM archived_messages m "
		  "WHERE m.user_id = ?1 AND m.dialog_id = ?2 AND m.kind = 2 "
		  "AND (m.topic_id = ?3 OR ?3 = 0) "
		  "AND (m.id > ?4 OR ?4 = 0) "
		  "AND (m.id < ?5 OR ?5 = 0) "
		  "ORDER BY m.id DESC LIMIT ?6;";
	Statement stmt(db, sql);
	if (!stmt.valid()) {
		return {};
	}
	sqlite3_bind_int64(stmt.get(), 1, userId);
	sqlite3_bind_int64(stmt.get(), 2, dialogId);
	sqlite3_bind_int64(stmt.get(), 3, topicId);
	sqlite3_bind_int64(stmt.get(), 4, minId);
	sqlite3_bind_int64(stmt.get(), 5, maxId);
	if (hasQuery) {
		BindText(stmt.get(), 6, EscapeLikePattern(searchQuery));
		sqlite3_bind_int(stmt.get(), 7, totalLimit);
	} else {
		sqlite3_bind_int(stmt.get(), 6, totalLimit);
	}

	auto result = std::vector<ChatEditRecord>();
	while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
		result.push_back({
			.message = ReadMessageRow(stmt.get()),
			.nextEditText = ReadQString(stmt.get(), 21),
			.deletedFallbackText = ReadQString(stmt.get(), 22),
		});
	}
	return result;
}

bool hasDeletedMessages(ID userId, ID dialogId, ID topicId) {
	std::lock_guard lock(gArchiveMutex);
	const auto db = EnsureDatabaseLocked(false);
	if (!db) {
		return false;
	}
	Statement stmt(
		db,
		"SELECT 1 FROM archived_messages "
		"WHERE user_id = ?1 AND dialog_id = ?2 AND kind IN (0, 1) "
		"AND (topic_id = ?3 OR ?3 = 0) LIMIT 1;");
	if (!stmt.valid()) {
		return false;
	}
	sqlite3_bind_int64(stmt.get(), 1, userId);
	sqlite3_bind_int64(stmt.get(), 2, dialogId);
	sqlite3_bind_int64(stmt.get(), 3, topicId);
	return (sqlite3_step(stmt.get()) == SQLITE_ROW);
}

bool hasRevisions(ID userId, ID dialogId, ID messageId) {
	std::lock_guard lock(gArchiveMutex);
	const auto db = EnsureDatabaseLocked(false);
	if (!db) {
		return false;
	}
	Statement stmt(
		db,
		"SELECT 1 FROM archived_messages "
		"WHERE user_id = ?1 AND dialog_id = ?2 AND message_id = ?3 "
		"AND kind = 2 LIMIT 1;");
	if (!stmt.valid()) {
		return false;
	}
	sqlite3_bind_int64(stmt.get(), 1, userId);
	sqlite3_bind_int64(stmt.get(), 2, dialogId);
	sqlite3_bind_int64(stmt.get(), 3, messageId);
	return (sqlite3_step(stmt.get()) == SQLITE_ROW);
}

std::vector<PeerSummary> getPeerSummaries(ID userId) {
	auto result = std::vector<PeerSummary>();
	{
		std::lock_guard lock(gArchiveMutex);
		const auto db = EnsureDatabaseLocked(false);
		if (!db) {
			return {};
		}
		Statement stmt(
			db,
			"SELECT "
			"m.user_id, m.dialog_id, "
			"COALESCE(p.peer_type, 0), "
			"COALESCE(p.title, ''), "
			"COALESCE(p.username, ''), "
			"SUM(CASE WHEN m.kind = 0 THEN 1 ELSE 0 END), "
			"SUM(CASE WHEN m.kind = 1 THEN 1 ELSE 0 END), "
			"SUM(CASE WHEN m.kind = 2 THEN 1 ELSE 0 END), "
			"SUM(CASE WHEN m.media_path != '' OR m.thumb_path != '' THEN 1 ELSE 0 END), "
			"MAX(m.entity_create_date) "
			"FROM archived_messages m "
			"LEFT JOIN peers p ON p.user_id = m.user_id AND p.dialog_id = m.dialog_id "
			"WHERE m.user_id = ?1 "
			"GROUP BY m.user_id, m.dialog_id "
			"ORDER BY MAX(m.entity_create_date) DESC;");
		if (!stmt.valid()) {
			return {};
		}
		sqlite3_bind_int64(stmt.get(), 1, userId);
		while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
			auto summary = PeerSummary();
			summary.userId = sqlite3_column_int64(stmt.get(), 0);
			summary.dialogId = sqlite3_column_int64(stmt.get(), 1);
			summary.peerType = sqlite3_column_int(stmt.get(), 2);
			summary.title = ReadQString(stmt.get(), 3);
			summary.username = ReadQString(stmt.get(), 4);
			summary.deletedCount = sqlite3_column_int(stmt.get(), 5);
			summary.viewOnceCount = sqlite3_column_int(stmt.get(), 6);
			summary.editedCount = sqlite3_column_int(stmt.get(), 7);
			summary.mediaCount = sqlite3_column_int(stmt.get(), 8);
			summary.lastDate = sqlite3_column_int(stmt.get(), 9);
			result.push_back(std::move(summary));
		}
	}
	for (auto &summary : result) {
		summary.totalBytes = DirectorySizeBytes(
			mediaDirectory(summary.userId, summary.dialogId));
	}
	return result;
}

ArchiveStats getStats(std::optional<ID> userId) {
	auto stats = ArchiveStats();
	{
		std::lock_guard lock(gArchiveMutex);
		const auto db = EnsureDatabaseLocked(false);
		if (!db) {
			if (!userId.has_value()) {
				stats.totalBytes = ArchiveStorageBytes();
			}
			return stats;
		}
		const auto sql = userId.has_value()
			? "SELECT COUNT(DISTINCT dialog_id), COUNT(*), "
			  "SUM(CASE WHEN media_path != '' OR thumb_path != '' THEN 1 ELSE 0 END) "
			  "FROM archived_messages WHERE user_id = ?1;"
			: "SELECT COUNT(DISTINCT user_id || ':' || dialog_id), COUNT(*), "
			  "SUM(CASE WHEN media_path != '' OR thumb_path != '' THEN 1 ELSE 0 END) "
			  "FROM archived_messages;";
		Statement stmt(db, sql);
		if (stmt.valid()) {
			if (userId.has_value()) {
				sqlite3_bind_int64(stmt.get(), 1, *userId);
			}
			if (sqlite3_step(stmt.get()) == SQLITE_ROW) {
				stats.peerCount = sqlite3_column_int(stmt.get(), 0);
				stats.messageCount = sqlite3_column_int(stmt.get(), 1);
				stats.mediaCount = sqlite3_column_int(stmt.get(), 2);
			}
		}
	}
	if (userId.has_value()) {
		stats.totalBytes = DirectorySizeBytes(
			rootPath() + u"/media/"_q + QString::number(*userId));
	} else {
		stats.totalBytes = ArchiveStorageBytes();
	}
	return stats;
}

void removeDeletedMessage(ID userId, ID dialogId, ID messageId) {
	{
		std::lock_guard lock(gArchiveMutex);
		const auto db = EnsureDatabaseLocked(false);
		if (!db) {
			return;
		}
		auto paths = std::vector<QString>();
		{
			Statement sel(
				db,
				"SELECT media_path, thumb_path FROM archived_messages "
				"WHERE user_id = ?1 AND dialog_id = ?2 AND message_id = ?3 "
				"AND kind IN (0, 1);");
			if (sel.valid()) {
				sqlite3_bind_int64(sel.get(), 1, userId);
				sqlite3_bind_int64(sel.get(), 2, dialogId);
				sqlite3_bind_int64(sel.get(), 3, messageId);
				while (sqlite3_step(sel.get()) == SQLITE_ROW) {
					paths.push_back(ReadQString(sel.get(), 0));
					paths.push_back(ReadQString(sel.get(), 1));
				}
			}
		}
		Statement del(
			db,
			"DELETE FROM archived_messages "
			"WHERE user_id = ?1 AND dialog_id = ?2 AND message_id = ?3 "
			"AND kind IN (0, 1);");
		if (del.valid()) {
			sqlite3_bind_int64(del.get(), 1, userId);
			sqlite3_bind_int64(del.get(), 2, dialogId);
			sqlite3_bind_int64(del.get(), 3, messageId);
			sqlite3_step(del.get());
		}
		RemoveUnreferencedFilesLocked(db, paths);
		PruneEmptyPeerLocked(db, userId, dialogId);
	}
	NotifyChanges();
}

void removeEditedMessage(ID fakeId) {
	{
		std::lock_guard lock(gArchiveMutex);
		const auto db = EnsureDatabaseLocked(false);
		if (!db) {
			return;
		}
		auto userId = ID(0);
		auto dialogId = ID(0);
		auto paths = std::vector<QString>();
		{
			Statement sel(
				db,
				"SELECT user_id, dialog_id, media_path, thumb_path "
				"FROM archived_messages WHERE id = ?1 AND kind = 2;");
			if (sel.valid()) {
				sqlite3_bind_int64(sel.get(), 1, fakeId);
				if (sqlite3_step(sel.get()) == SQLITE_ROW) {
					userId = sqlite3_column_int64(sel.get(), 0);
					dialogId = sqlite3_column_int64(sel.get(), 1);
					paths.push_back(ReadQString(sel.get(), 2));
					paths.push_back(ReadQString(sel.get(), 3));
				}
			}
		}
		Statement del(
			db,
			"DELETE FROM archived_messages WHERE id = ?1 AND kind = 2;");
		if (del.valid()) {
			sqlite3_bind_int64(del.get(), 1, fakeId);
			sqlite3_step(del.get());
		}
		RemoveUnreferencedFilesLocked(db, paths);
		if (userId != 0 || dialogId != 0) {
			PruneEmptyPeerLocked(db, userId, dialogId);
		}
	}
	NotifyChanges();
}

void clearDeletedMessages(ID userId, ID dialogId, ID topicId) {
	{
		std::lock_guard lock(gArchiveMutex);
		const auto db = EnsureDatabaseLocked(false);
		if (!db) {
			return;
		}
		auto paths = std::vector<QString>();
		{
			Statement sel(
				db,
				"SELECT media_path, thumb_path FROM archived_messages "
				"WHERE user_id = ?1 AND dialog_id = ?2 AND kind IN (0, 1) "
				"AND (topic_id = ?3 OR ?3 = 0);");
			if (sel.valid()) {
				sqlite3_bind_int64(sel.get(), 1, userId);
				sqlite3_bind_int64(sel.get(), 2, dialogId);
				sqlite3_bind_int64(sel.get(), 3, topicId);
				while (sqlite3_step(sel.get()) == SQLITE_ROW) {
					paths.push_back(ReadQString(sel.get(), 0));
					paths.push_back(ReadQString(sel.get(), 1));
				}
			}
		}
		Statement del(
			db,
			"DELETE FROM archived_messages "
			"WHERE user_id = ?1 AND dialog_id = ?2 AND kind IN (0, 1) "
			"AND (topic_id = ?3 OR ?3 = 0);");
		if (del.valid()) {
			sqlite3_bind_int64(del.get(), 1, userId);
			sqlite3_bind_int64(del.get(), 2, dialogId);
			sqlite3_bind_int64(del.get(), 3, topicId);
			sqlite3_step(del.get());
		}
		RemoveUnreferencedFilesLocked(db, paths);
		PruneEmptyPeerLocked(db, userId, dialogId);
	}
	NotifyChanges();
}

void clearDialogArchive(ID userId, ID dialogId) {
	AyuArchiveMedia::cancelForDialog(userId, dialogId);
	{
		std::lock_guard lock(gArchiveMutex);
		if (const auto db = EnsureDatabaseLocked(false)) {
			Statement delMsgs(
				db,
				"DELETE FROM archived_messages "
				"WHERE user_id = ?1 AND dialog_id = ?2;");
			if (delMsgs.valid()) {
				sqlite3_bind_int64(delMsgs.get(), 1, userId);
				sqlite3_bind_int64(delMsgs.get(), 2, dialogId);
				sqlite3_step(delMsgs.get());
			}
			Statement delPeer(
				db,
				"DELETE FROM peers WHERE user_id = ?1 AND dialog_id = ?2;");
			if (delPeer.valid()) {
				sqlite3_bind_int64(delPeer.get(), 1, userId);
				sqlite3_bind_int64(delPeer.get(), 2, dialogId);
				sqlite3_step(delPeer.get());
			}
		}
		const auto dir = mediaDirectory(userId, dialogId);
		if (QDir(dir).exists()) {
			QDir(dir).removeRecursively();
		}
		const auto accountDir = rootPath()
			+ u"/media/"_q
			+ QString::number(userId);
		QDir(accountDir).rmdir(QString::number(dialogId));
		QDir(rootPath() + u"/media"_q).rmdir(QString::number(userId));
	}
	NotifyChanges();
}

void clearAll() {
	gGeneration.fetch_add(1);
	gSyntheticIdEpoch.fetch_add(1);
	AyuArchiveMedia::cancelAll();
	{
		std::lock_guard lock(gArchiveMutex);
		CloseLocked(false);
		for (const auto &suffix : { u""_q, u"-wal"_q, u"-shm"_q }) {
			const auto path = DatabaseFilePath() + suffix;
			if (QFile::exists(path)) {
				QFile::remove(path);
			}
		}
		const auto mediaDir = rootPath() + u"/media"_q;
		if (QDir(mediaDir).exists()) {
			QDir(mediaDir).removeRecursively();
		}
		// Remove the root folder only when empty so local_extras.db survives.
		const auto dir = rootPath();
		if (QDir(dir).isEmpty()) {
			QDir().rmdir(dir);
		}
	}
	NotifyChanges();
}

} // namespace AyuArchive
