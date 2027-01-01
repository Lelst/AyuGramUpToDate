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
#include "base/call_delayed.h"
#include "base/flat_map.h"
#include "base/flat_set.h"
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

#include <crl/crl_async.h>
#include <crl/crl_on_main.h>
#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QDirIterator>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <mutex>

namespace AyuArchive {
namespace {

constexpr auto kSchemaVersion = 3;
constexpr auto kSnapshotFlushBatch = size_t(100);
constexpr auto kMaxPendingSnapshots = size_t(2000);
constexpr auto kMaxCachedPerDialog = 5000;
constexpr auto kSnapshotFlushDelay = crl::time(1200);

constexpr auto kSelectCachedColumns =
	"user_id, dialog_id, peer_type, message_id, grouped_id, "
	"peer_id, from_id, topic_id, date, flags, edit_date, views, "
	"post_author, text, text_entities, media_kind, mime_type, "
	"file_name, media_width, media_height, media_duration, "
	"media_size, ttl_seconds, is_view_once, media_meta, media_cache, "
	"sublist_peer_id";

struct CachedSnapshot {
	ID userId = 0;
	ID dialogId = 0;
	int peerType = 0;
	QString peerTitle;
	QString peerUsername;
	ID senderDialogId = 0;
	int senderPeerType = 0;
	QString senderTitle;
	QString senderUsername;
	int messageId = 0;
	uint64 groupedId = 0;
	ID peerIdRaw = 0;
	ID fromIdRaw = 0;
	ID topicId = 0;
	ID sublistPeerId = 0;
	int date = 0;
	int flags = 0;
	int editDate = 0;
	int views = 0;
	std::string postAuthor;
	std::string text;
	std::vector<char> textEntities;
	int mediaKind = 0;
	QString mimeType;
	QString fileName;
	int mediaWidth = 0;
	int mediaHeight = 0;
	int64 mediaDuration = 0;
	int64 mediaSize = 0;
	int ttlSeconds = 0;
	bool isViewOnce = false;
	std::string mediaMetaJson;
	std::string mediaCacheJson;
	int updatedAt = 0;
};

struct PendingMediaCapture {
	ID recordId = 0;
	ID userId = 0;
	uint64 generation = 0;
	uint64 dialogGeneration = 0;
	ID dialogId = 0;
	MediaMeta meta;
	std::string mediaCacheJson;
};

std::mutex gArchiveMutex;
std::mutex gPendingMutex;
std::mutex gDeletedDialogsMutex;
sqlite3 *gDb = nullptr;
QString gOpenedDbPath;
bool gQuitConnected = false;
std::vector<CachedSnapshot> gPendingSnapshots;
bool gDeletedDialogsLoaded = false;
base::flat_set<std::pair<ID, ID>> gDeletedDialogs;
base::flat_map<std::pair<ID, ID>, uint64> gDialogGenerations;
std::atomic<bool> gSnapshotFlushScheduled{ false };
std::atomic<bool> gFlushQueued{ false };
std::atomic<bool> gShuttingDown{ false };

[[nodiscard]] size_t PendingSnapshotCount() {
	std::lock_guard lock(gPendingMutex);
	return gPendingSnapshots.size();
}

[[nodiscard]] uint64 DialogGenerationLocked(ID userId, ID dialogId) {
	const auto it = gDialogGenerations.find({ userId, dialogId });
	return (it != gDialogGenerations.end()) ? it->second : uint64(0);
}

void BumpDialogGenerationLocked(ID userId, ID dialogId) {
	gDialogGenerations[{ userId, dialogId }] += 1;
}

[[nodiscard]] bool HasPendingSnapshots() {
	std::lock_guard lock(gPendingMutex);
	return !gPendingSnapshots.empty();
}

[[nodiscard]] bool HasPendingSnapshotsForDialog(ID userId, ID dialogId) {
	std::lock_guard lock(gPendingMutex);
	for (const auto &s : gPendingSnapshots) {
		if (s.userId == userId && s.dialogId == dialogId) {
			return true;
		}
	}
	return false;
}

void MarkDialogHasDeleted(ID userId, ID dialogId) {
	std::lock_guard lock(gDeletedDialogsMutex);
	if (gDeletedDialogsLoaded) {
		gDeletedDialogs.emplace(userId, dialogId);
	}
}

void ClearDeletedDialogsCache() {
	std::lock_guard lock(gDeletedDialogsMutex);
	gDeletedDialogs.clear();
	gDeletedDialogsLoaded = false;
}

void RemoveDialogFromDeletedCache(ID userId, ID dialogId) {
	std::lock_guard lock(gDeletedDialogsMutex);
	if (gDeletedDialogsLoaded) {
		gDeletedDialogs.remove({ userId, dialogId });
	}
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

void ExecPragma(sqlite3 *db, const char *sql) {
	if (!ExecSql(db, sql)) {
		LOG(("AyuArchive: Pragma failed: %1").arg(QString::fromLatin1(sql)));
	}
}

class Statement final {
public:
	Statement(sqlite3 *db, const char *sql);
	Statement(const Statement &) = delete;
	Statement &operator=(const Statement &) = delete;
	~Statement();

	[[nodiscard]] bool valid() const;
	[[nodiscard]] sqlite3_stmt *get() const;

private:
	sqlite3_stmt *_stmt = nullptr;

};

class Transaction final {
public:
	explicit Transaction(sqlite3 *db);
	Transaction(const Transaction &) = delete;
	Transaction &operator=(const Transaction &) = delete;
	~Transaction();

	[[nodiscard]] bool active() const;
	[[nodiscard]] bool commit();

private:
	sqlite3 *_db = nullptr;
	bool _active = false;
	bool _committed = false;

};

Statement::Statement(sqlite3 *db, const char *sql) {
	if (db
		&& sqlite3_prepare_v2(db, sql, -1, &_stmt, nullptr) != SQLITE_OK) {
		LOG(("AyuArchive: Failed to prepare SQL (%1): %2")
			.arg(
				QString::fromLatin1(sql),
				QString::fromUtf8(sqlite3_errmsg(db))));
		_stmt = nullptr;
	}
}

Statement::~Statement() {
	if (_stmt) {
		sqlite3_finalize(_stmt);
	}
}

bool Statement::valid() const {
	return (_stmt != nullptr);
}

sqlite3_stmt *Statement::get() const {
	return _stmt;
}

Transaction::Transaction(sqlite3 *db)
: _db(db) {
	if (_db) {
		_active = ExecSql(_db, "BEGIN IMMEDIATE;");
	}
}

Transaction::~Transaction() {
	if (_db && _active && !_committed && !sqlite3_get_autocommit(_db)) {
		if (!ExecSql(_db, "ROLLBACK;")) {
			LOG(("AyuArchive: Failed to rollback transaction"));
		}
	}
}

bool Transaction::active() const {
	return _active;
}

bool Transaction::commit() {
	if (!_db || !_active) {
		return false;
	}
	if (ExecSql(_db, "COMMIT;")) {
		_committed = true;
		return true;
	}
	if (!sqlite3_get_autocommit(_db)) {
		if (!ExecSql(_db, "ROLLBACK;")) {
			LOG(("AyuArchive: Failed to rollback after COMMIT error"));
		}
	}
	_active = false;
	return false;
}

void RefreshDialogHasDeletedLocked(sqlite3 *db, ID userId, ID dialogId) {
	if (!db) {
		return;
	}
	auto hasAny = false;
	Statement check(
		db,
		"SELECT 1 FROM archived_messages "
		"WHERE user_id = ?1 AND dialog_id = ?2 AND kind = 0 LIMIT 1;");
	if (check.valid()) {
		sqlite3_bind_int64(check.get(), 1, userId);
		sqlite3_bind_int64(check.get(), 2, dialogId);
		hasAny = (sqlite3_step(check.get()) == SQLITE_ROW);
	}
	std::lock_guard lock(gDeletedDialogsMutex);
	if (gDeletedDialogsLoaded) {
		if (hasAny) {
			gDeletedDialogs.emplace(userId, dialogId);
		} else {
			gDeletedDialogs.remove({ userId, dialogId });
		}
	}
}

std::atomic<uint64> gGeneration{ 1 };
std::atomic<uint64> gSyntheticIdEpoch{ 1 };

rpl::event_stream<> &ChangesStream() {
	static auto stream = rpl::event_stream<>();
	return stream;
}

void NotifyChanges() {
	if (gShuttingDown.load()) {
		return;
	}
	crl::on_main([] {
		if (!gShuttingDown.load()) {
			ChangesStream().fire({});
		}
	});
}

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

[[nodiscard]] int ReadSchemaVersionLocked(sqlite3 *db) {
	sqlite3_stmt *stmt = nullptr;
	const auto rc = sqlite3_prepare_v2(
		db,
		"SELECT version FROM schema_version WHERE id = 1 LIMIT 1;",
		-1,
		&stmt,
		nullptr);
	if (rc != SQLITE_OK || !stmt) {
		return 0;
	}
	const auto guard = gsl::finally([&] {
		sqlite3_finalize(stmt);
	});
	return (sqlite3_step(stmt) == SQLITE_ROW)
		? sqlite3_column_int(stmt, 0)
		: 0;
}

[[nodiscard]] bool HasColumnLocked(
		sqlite3 *db,
		const char *table,
		const char *column) {
	const auto sql = std::string("PRAGMA table_info(") + table + ");";
	Statement stmt(db, sql.c_str());
	if (!stmt.valid()) {
		return false;
	}
	while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
		if (ReadText(stmt.get(), 1) == column) {
			return true;
		}
	}
	return false;
}

[[nodiscard]] bool CreateSchema(sqlite3 *db) {
	if (ReadSchemaVersionLocked(db) >= kSchemaVersion) {
		return true;
	}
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
			media_meta TEXT NOT NULL,
			sublist_peer_id INTEGER NOT NULL DEFAULT 0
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
		CREATE TABLE IF NOT EXISTS cached_messages (
			user_id INTEGER NOT NULL,
			dialog_id INTEGER NOT NULL,
			peer_type INTEGER NOT NULL,
			message_id INTEGER NOT NULL,
			grouped_id INTEGER NOT NULL,
			peer_id INTEGER NOT NULL,
			from_id INTEGER NOT NULL,
			topic_id INTEGER NOT NULL,
			date INTEGER NOT NULL,
			flags INTEGER NOT NULL,
			edit_date INTEGER NOT NULL,
			views INTEGER NOT NULL,
			post_author TEXT NOT NULL,
			text TEXT NOT NULL,
			text_entities BLOB NOT NULL,
			media_kind INTEGER NOT NULL,
			mime_type TEXT NOT NULL,
			file_name TEXT NOT NULL,
			media_width INTEGER NOT NULL,
			media_height INTEGER NOT NULL,
			media_duration INTEGER NOT NULL,
			media_size INTEGER NOT NULL,
			ttl_seconds INTEGER NOT NULL,
			is_view_once INTEGER NOT NULL,
			media_meta TEXT NOT NULL,
			media_cache TEXT NOT NULL,
			updated_at INTEGER NOT NULL,
			sublist_peer_id INTEGER NOT NULL DEFAULT 0,
			PRIMARY KEY (user_id, dialog_id, message_id)
		);
		CREATE INDEX IF NOT EXISTS idx_cached_nonchannel_lookup
			ON cached_messages (user_id, message_id, peer_type);
		CREATE INDEX IF NOT EXISTS idx_cached_dialog_date
			ON cached_messages (user_id, dialog_id, message_id);
	)SQL";
	if (!ExecSql(db, schemaSql)) {
		return false;
	}
	if (!HasColumnLocked(db, "archived_messages", "sublist_peer_id")) {
		if (!ExecSql(
				db,
				"ALTER TABLE archived_messages "
				"ADD COLUMN sublist_peer_id INTEGER NOT NULL DEFAULT 0;")) {
			return false;
		}
	}
	if (!HasColumnLocked(db, "cached_messages", "sublist_peer_id")) {
		if (!ExecSql(
				db,
				"ALTER TABLE cached_messages "
				"ADD COLUMN sublist_peer_id INTEGER NOT NULL DEFAULT 0;")) {
			return false;
		}
	}
	Statement ver(
		db,
		"INSERT OR REPLACE INTO schema_version (id, version) VALUES (1, ?1);");
	if (!ver.valid()) {
		return false;
	}
	sqlite3_bind_int(ver.get(), 1, kSchemaVersion);
	return (sqlite3_step(ver.get()) == SQLITE_DONE);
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
sqlite3 *EnsureDatabaseLocked(
		bool createIfMissing,
		bool allowDuringShutdown = false) {
	if (gShuttingDown.load() && !allowDuringShutdown) {
		return nullptr;
	}
	const auto dbPath = DatabaseFilePath();
	if (gDb) {
		// If the user deleted the folder/file externally, reopen cleanly.
		if (gOpenedDbPath != dbPath || !QFile::exists(dbPath)) {
			CloseLocked(false);
			ClearDeletedDialogsCache();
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
	ExecPragma(gDb, "PRAGMA busy_timeout=5000;");
	ExecPragma(gDb, "PRAGMA journal_mode=WAL;");
	ExecPragma(gDb, "PRAGMA synchronous=NORMAL;");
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
	if (const auto channel = peer->asChannel()) {
		return channel->isMegagroup() ? 3 : 2;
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

void UpsertPeerByFieldsLocked(
		sqlite3 *db,
		ID userId,
		ID dialogId,
		int peerType,
		const QString &title,
		const QString &username) {
	Statement stmt(
		db,
		"INSERT INTO peers (user_id, dialog_id, peer_type, title, username, updated_at) "
		"VALUES (?1, ?2, ?3, ?4, ?5, ?6) "
		"ON CONFLICT(user_id, dialog_id) DO UPDATE SET "
		"peer_type = excluded.peer_type, "
		"title = CASE WHEN excluded.title != '' THEN excluded.title ELSE peers.title END, "
		"username = CASE WHEN excluded.username != '' THEN excluded.username ELSE peers.username END, "
		"updated_at = excluded.updated_at;");
	if (!stmt.valid()) {
		return;
	}
	sqlite3_bind_int64(stmt.get(), 1, userId);
	sqlite3_bind_int64(stmt.get(), 2, dialogId);
	sqlite3_bind_int(stmt.get(), 3, peerType);
	BindQString(stmt.get(), 4, title);
	BindQString(stmt.get(), 5, username);
	sqlite3_bind_int64(stmt.get(), 6, base::unixtime::now());
	sqlite3_step(stmt.get());
}

void UpsertPeerLocked(sqlite3 *db, ID userId, not_null<PeerData*> peer) {
	UpsertPeerByFieldsLocked(
		db,
		userId,
		getDialogIdFromPeer(peer),
		PeerTypeForPeer(peer),
		peer->name(),
		PeerUsernameForPeer(peer));
}

void UpsertItemPeersLocked(
		sqlite3 *db,
		ID userId,
		not_null<HistoryItem*> item) {
	const auto peer = item->history()->peer;
	UpsertPeerLocked(db, userId, peer);
	const auto from = item->from();
	if (from != peer) {
		UpsertPeerLocked(db, userId, from);
	}
}

[[nodiscard]] bool IsPeerTypeArchiveAllowed(int peerType) {
	const auto &settings = AyuSettings::getInstance();
	if (peerType == 0) {
		return settings.archivePrivateChats();
	}
	if (peerType == 2) {
		return settings.archiveChannels();
	}
	return settings.archiveGroups();
}

void RestorePendingSnapshots(std::vector<CachedSnapshot> &&batch) {
	if (batch.empty() || gShuttingDown.load()) {
		return;
	}
	std::lock_guard lock(gPendingMutex);
	batch.insert(
		batch.end(),
		std::make_move_iterator(gPendingSnapshots.begin()),
		std::make_move_iterator(gPendingSnapshots.end()));
	if (batch.size() > kMaxPendingSnapshots) {
		const auto excess = batch.size() - kMaxPendingSnapshots;
		batch.erase(batch.begin(), batch.begin() + excess);
	}
	gPendingSnapshots = std::move(batch);
}

bool FlushPendingSnapshotsLocked(sqlite3 *db) {
	if (!db || !HasPendingSnapshots()) {
		return false;
	}
	auto tx = Transaction(db);
	if (!tx.active()) {
		return false;
	}
	auto batch = std::vector<CachedSnapshot>();
	{
		std::lock_guard lock(gPendingMutex);
		if (gPendingSnapshots.empty()) {
			return false;
		}
		batch = std::move(gPendingSnapshots);
		gPendingSnapshots.clear();
	}

	Statement upsertPeer(
		db,
		"INSERT INTO peers (user_id, dialog_id, peer_type, title, username, updated_at) "
		"VALUES (?1, ?2, ?3, ?4, ?5, ?6) "
		"ON CONFLICT(user_id, dialog_id) DO UPDATE SET "
		"peer_type = excluded.peer_type, "
		"title = CASE WHEN excluded.title != '' THEN excluded.title ELSE peers.title END, "
		"username = CASE WHEN excluded.username != '' THEN excluded.username ELSE peers.username END, "
		"updated_at = excluded.updated_at;");
	Statement upsertCache(
		db,
		"INSERT INTO cached_messages ("
		"user_id, dialog_id, peer_type, message_id, grouped_id, peer_id, "
		"from_id, topic_id, date, flags, edit_date, views, post_author, "
		"text, text_entities, media_kind, mime_type, file_name, media_width, "
		"media_height, media_duration, media_size, ttl_seconds, is_view_once, "
		"media_meta, media_cache, updated_at, sublist_peer_id"
		") VALUES ("
		"?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, "
		"?14, ?15, ?16, ?17, ?18, ?19, ?20, ?21, ?22, ?23, ?24, ?25, ?26, ?27, ?28"
		") ON CONFLICT(user_id, dialog_id, message_id) DO UPDATE SET "
		"peer_type = excluded.peer_type, "
		"grouped_id = excluded.grouped_id, "
		"peer_id = excluded.peer_id, "
		"from_id = excluded.from_id, "
		"topic_id = excluded.topic_id, "
		"date = excluded.date, "
		"flags = excluded.flags, "
		"edit_date = excluded.edit_date, "
		"views = excluded.views, "
		"post_author = excluded.post_author, "
		"text = excluded.text, "
		"text_entities = excluded.text_entities, "
		"media_kind = excluded.media_kind, "
		"mime_type = excluded.mime_type, "
		"file_name = excluded.file_name, "
		"media_width = excluded.media_width, "
		"media_height = excluded.media_height, "
		"media_duration = excluded.media_duration, "
		"media_size = excluded.media_size, "
		"ttl_seconds = excluded.ttl_seconds, "
		"is_view_once = excluded.is_view_once, "
		"media_meta = excluded.media_meta, "
		"media_cache = excluded.media_cache, "
		"updated_at = excluded.updated_at, "
		"sublist_peer_id = excluded.sublist_peer_id;");
	if (!upsertCache.valid()) {
		RestorePendingSnapshots(std::move(batch));
		return false;
	}

	struct PeerUpsert {
		int peerType = 0;
		QString title;
		QString username;
	};
	auto uniquePeers = base::flat_map<std::pair<ID, ID>, PeerUpsert>();
	const auto collectPeer = [&](
			ID userId,
			ID dialogId,
			int peerType,
			const QString &title,
			const QString &username) {
		auto &entry = uniquePeers[{ userId, dialogId }];
		entry.peerType = peerType;
		if (!title.isEmpty()) {
			entry.title = title;
		}
		if (!username.isEmpty()) {
			entry.username = username;
		}
	};
	for (const auto &s : batch) {
		collectPeer(s.userId, s.dialogId, s.peerType, s.peerTitle, s.peerUsername);
		if (s.senderDialogId != 0
			&& s.senderDialogId != s.dialogId
			&& (!s.senderTitle.isEmpty() || !s.senderUsername.isEmpty())) {
			collectPeer(
				s.userId,
				s.senderDialogId,
				s.senderPeerType,
				s.senderTitle,
				s.senderUsername);
		}
	}
	if (upsertPeer.valid()) {
		const auto now = base::unixtime::now();
		for (const auto &[key, info] : uniquePeers) {
			sqlite3_reset(upsertPeer.get());
			sqlite3_clear_bindings(upsertPeer.get());
			sqlite3_bind_int64(upsertPeer.get(), 1, key.first);
			sqlite3_bind_int64(upsertPeer.get(), 2, key.second);
			sqlite3_bind_int(upsertPeer.get(), 3, info.peerType);
			BindQString(upsertPeer.get(), 4, info.title);
			BindQString(upsertPeer.get(), 5, info.username);
			sqlite3_bind_int64(upsertPeer.get(), 6, now);
			if (sqlite3_step(upsertPeer.get()) != SQLITE_DONE) {
				RestorePendingSnapshots(std::move(batch));
				return false;
			}
		}
	}

	auto touchedDialogs = base::flat_set<std::pair<ID, ID>>();
	for (const auto &s : batch) {
		sqlite3_reset(upsertCache.get());
		sqlite3_clear_bindings(upsertCache.get());
		sqlite3_bind_int64(upsertCache.get(), 1, s.userId);
		sqlite3_bind_int64(upsertCache.get(), 2, s.dialogId);
		sqlite3_bind_int(upsertCache.get(), 3, s.peerType);
		sqlite3_bind_int(upsertCache.get(), 4, s.messageId);
		sqlite3_bind_int64(upsertCache.get(), 5, int64(s.groupedId));
		sqlite3_bind_int64(upsertCache.get(), 6, s.peerIdRaw);
		sqlite3_bind_int64(upsertCache.get(), 7, s.fromIdRaw);
		sqlite3_bind_int64(upsertCache.get(), 8, s.topicId);
		sqlite3_bind_int(upsertCache.get(), 9, s.date);
		sqlite3_bind_int(upsertCache.get(), 10, s.flags);
		sqlite3_bind_int(upsertCache.get(), 11, s.editDate);
		sqlite3_bind_int(upsertCache.get(), 12, s.views);
		BindText(upsertCache.get(), 13, s.postAuthor);
		BindText(upsertCache.get(), 14, s.text);
		BindBlob(upsertCache.get(), 15, s.textEntities);
		sqlite3_bind_int(upsertCache.get(), 16, s.mediaKind);
		BindQString(upsertCache.get(), 17, s.mimeType);
		BindQString(upsertCache.get(), 18, s.fileName);
		sqlite3_bind_int(upsertCache.get(), 19, s.mediaWidth);
		sqlite3_bind_int(upsertCache.get(), 20, s.mediaHeight);
		sqlite3_bind_int64(upsertCache.get(), 21, s.mediaDuration);
		sqlite3_bind_int64(upsertCache.get(), 22, s.mediaSize);
		sqlite3_bind_int(upsertCache.get(), 23, s.ttlSeconds);
		sqlite3_bind_int(upsertCache.get(), 24, s.isViewOnce ? 1 : 0);
		BindText(upsertCache.get(), 25, s.mediaMetaJson);
		BindText(upsertCache.get(), 26, s.mediaCacheJson);
		sqlite3_bind_int(upsertCache.get(), 27, s.updatedAt);
		sqlite3_bind_int64(upsertCache.get(), 28, s.sublistPeerId);
		if (sqlite3_step(upsertCache.get()) != SQLITE_DONE) {
			RestorePendingSnapshots(std::move(batch));
			return false;
		}
		touchedDialogs.emplace(s.userId, s.dialogId);
	}

	if (!touchedDialogs.empty()) {
		Statement prune(
			db,
			"DELETE FROM cached_messages "
			"WHERE user_id = ?1 AND dialog_id = ?2 AND message_id IN ("
			"SELECT message_id FROM cached_messages "
			"WHERE user_id = ?1 AND dialog_id = ?2 "
			"ORDER BY message_id DESC LIMIT -1 OFFSET ?3);");
		if (prune.valid()) {
			for (const auto &[uid, did] : touchedDialogs) {
				sqlite3_reset(prune.get());
				sqlite3_clear_bindings(prune.get());
				sqlite3_bind_int64(prune.get(), 1, uid);
				sqlite3_bind_int64(prune.get(), 2, did);
				sqlite3_bind_int(prune.get(), 3, kMaxCachedPerDialog);
				sqlite3_step(prune.get());
			}
		}
	}

	if (!tx.commit()) {
		RestorePendingSnapshots(std::move(batch));
		return false;
	}
	return true;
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

void RemoveOrphanedMediaFile(const QString &relPath) {
	if (relPath.isEmpty()) {
		return;
	}
	const auto abs = absolutePath(relPath);
	if (abs.isEmpty()) {
		return;
	}
	if (QFile::exists(abs)) {
		QFile::remove(abs);
	}
	const auto dir = QFileInfo(abs).dir();
	const auto dialogName = dir.dirName();
	auto accountDir = dir;
	if (accountDir.cdUp()) {
		accountDir.rmdir(dialogName);
		const auto userName = accountDir.dirName();
		auto mediaDir = accountDir;
		if (mediaDir.cdUp() && mediaDir.dirName() == u"media"_q) {
			mediaDir.rmdir(userName);
		}
	}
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
	const auto dir = mediaDirectory(userId, dialogId);
	if (QDir(dir).exists()) {
		QDir(dir).removeRecursively();
	}
	const auto accountDir = rootPath()
		+ u"/media/"_q
		+ QString::number(userId);
	QDir(accountDir).rmdir(QString::number(dialogId));
	QDir(rootPath() + u"/media"_q).rmdir(QString::number(userId));

	Statement checkCached(
		db,
		"SELECT 1 FROM cached_messages "
		"WHERE user_id = ?1 AND dialog_id = ?2 LIMIT 1;");
	if (!checkCached.valid()) {
		return;
	}
	sqlite3_bind_int64(checkCached.get(), 1, userId);
	sqlite3_bind_int64(checkCached.get(), 2, dialogId);
	if (sqlite3_step(checkCached.get()) == SQLITE_ROW) {
		return;
	}

	const auto absDialogId = std::abs(dialogId);
	Statement checkSender(
		db,
		"SELECT 1 FROM archived_messages "
		"WHERE user_id = ?1 AND from_id = ?2 LIMIT 1;");
	if (!checkSender.valid()) {
		return;
	}
	sqlite3_bind_int64(checkSender.get(), 1, userId);
	sqlite3_bind_int64(checkSender.get(), 2, absDialogId);
	if (sqlite3_step(checkSender.get()) == SQLITE_ROW) {
		return;
	}

	Statement checkCachedSender(
		db,
		"SELECT 1 FROM cached_messages "
		"WHERE user_id = ?1 AND from_id = ?2 LIMIT 1;");
	if (!checkCachedSender.valid()) {
		return;
	}
	sqlite3_bind_int64(checkCachedSender.get(), 1, userId);
	sqlite3_bind_int64(checkCachedSender.get(), 2, absDialogId);
	if (sqlite3_step(checkCachedSender.get()) == SQLITE_ROW) {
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
}

[[nodiscard]] ID InsertRowLocked(
		sqlite3 *db,
		EntryKind kind,
		not_null<HistoryItem*> item,
		const MediaMeta &meta) {
	const auto peer = item->history()->peer;
	const auto userId = SessionUserId(&item->history()->session());
	const auto dialogId = getDialogIdFromPeer(peer);
	const auto topicId = item->history()->isForum()
		? item->topicRootId().bare
		: ID(0);
	const auto sublistPeerId = peer->isSelf()
		? ID(item->sublistPeerId().value)
		: ID(0);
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
		"media_duration, media_size, ttl_seconds, is_view_once, media_meta, "
		"sublist_peer_id"
		") VALUES ("
		"?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, "
		"?15, ?16, ?17, '', '', ?18, ?19, ?20, ?21, ?22, ?23, ?24, ?25, ?26, ?27);");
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
	sqlite3_bind_int64(stmt.get(), 27, sublistPeerId);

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
	gShuttingDown.store(false);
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
	if (gShuttingDown.exchange(true)) {
		return;
	}
	gGeneration.fetch_add(1);
	AyuArchiveMedia::cancelAll();
	std::lock_guard lock(gArchiveMutex);
	if (HasPendingSnapshots()) {
		if (const auto db = EnsureDatabaseLocked(true, true)) {
			FlushPendingSnapshotsLocked(db);
		} else {
			std::lock_guard pendingLock(gPendingMutex);
			gPendingSnapshots.clear();
		}
	}
	ClearDeletedDialogsCache();
	gDialogGenerations.clear();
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

namespace {

struct QueuedItemCapture {
	ID recordId = 0;
	uint64 generation = 0;
	HistoryItem *item = nullptr;
	bool forceCloud = false;
};

[[nodiscard]] bool ArchiveDeletedItemLocked(
		sqlite3 *db,
		not_null<HistoryItem*> item,
		uint64 gen,
		base::flat_set<std::pair<ID, ID>> &upsertedPeers,
		base::flat_set<std::pair<ID, ID>> &markedDialogs,
		std::vector<QueuedItemCapture> &captures) {
	if (!IsServerMsgId(item->id)
		|| !item->isRegular()
		|| !isMessageSavable(item)
		|| !isPeerArchiveAllowed(item->history()->peer)) {
		return false;
	}
	auto meta = ExtractMediaMeta(item);
	const auto isViewOnceMedia = (meta.ttlSeconds > 0 || meta.isViewOnce);
	if (isViewOnceMedia && !AyuSettings::getInstance().archiveViewOnceMedia()) {
		meta = MediaMeta();
	}
	const auto text = item->originalText().text;
	if (text.isEmpty() && meta.kind == MediaKind::None) {
		return false;
	}

	const auto peer = item->history()->peer;
	const auto userId = SessionUserId(&item->history()->session());
	const auto dialogId = getDialogIdFromPeer(peer);
	const auto msgId = item->id.bare;
	const auto forceCloud = (meta.ttlSeconds > 0 || meta.isViewOnce);

	if (upsertedPeers.emplace(userId, dialogId).second) {
		UpsertPeerLocked(db, userId, peer);
	}
	const auto from = item->from();
	if (from != peer) {
		const auto fromDialogId = getDialogIdFromPeer(from);
		if (upsertedPeers.emplace(userId, fromDialogId).second) {
			UpsertPeerLocked(db, userId, from);
		}
	}

	auto recordId = ID(0);
	auto needCapture = false;
	Statement find(
		db,
		"SELECT id, kind, media_path FROM archived_messages "
		"WHERE user_id = ?1 AND dialog_id = ?2 AND message_id = ?3 "
		"AND kind IN (0, 1) ORDER BY (kind = 0) DESC, (media_path != '') DESC, (thumb_path != '') DESC LIMIT 1;");
	if (find.valid()) {
		sqlite3_bind_int64(find.get(), 1, userId);
		sqlite3_bind_int64(find.get(), 2, dialogId);
		sqlite3_bind_int(find.get(), 3, msgId);
		if (sqlite3_step(find.get()) == SQLITE_ROW) {
			recordId = sqlite3_column_int64(find.get(), 0);
			const auto existingKind = sqlite3_column_int(find.get(), 1);
			const auto existingPath = ReadText(find.get(), 2);
			needCapture = existingPath.empty() && (meta.kind != MediaKind::None);

			const auto serializedText = AyuMapper::serializeTextWithEntities(item);
			if (existingKind == int(EntryKind::ViewOnce)) {
				Statement upd(
					db,
					"UPDATE archived_messages SET "
					"kind = 0, entity_create_date = ?1, text = ?2, "
					"text_entities = ?3, flags = ?4 WHERE id = ?5;");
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
			} else {
				Statement upd(
					db,
					"UPDATE archived_messages SET "
					"text = ?1, text_entities = ?2, flags = ?3 "
					"WHERE id = ?4;");
				if (upd.valid()) {
					BindText(upd.get(), 1, serializedText.first);
					BindBlob(upd.get(), 2, serializedText.second);
					sqlite3_bind_int(
						upd.get(),
						3,
						AyuMapper::mapItemFlagsToMTPFlags(item));
					sqlite3_bind_int64(upd.get(), 4, recordId);
					sqlite3_step(upd.get());
				}
			}
		}
	}

	if (!recordId) {
		recordId = InsertRowLocked(db, EntryKind::Deleted, item, meta);
		needCapture = (recordId > 0) && (meta.kind != MediaKind::None);
	}
	if (recordId <= 0) {
		return false;
	}
	markedDialogs.emplace(userId, dialogId);
	{
		std::lock_guard pendingLock(gPendingMutex);
		std::erase_if(gPendingSnapshots, [&](const CachedSnapshot &s) {
			return (s.userId == userId)
				&& (s.dialogId == dialogId)
				&& (s.messageId == msgId);
		});
	}
	Statement delCached(
		db,
		"DELETE FROM cached_messages "
		"WHERE user_id = ?1 AND dialog_id = ?2 AND message_id = ?3;");
	if (delCached.valid()) {
		sqlite3_bind_int64(delCached.get(), 1, userId);
		sqlite3_bind_int64(delCached.get(), 2, dialogId);
		sqlite3_bind_int(delCached.get(), 3, msgId);
		sqlite3_step(delCached.get());
	}
	if (needCapture) {
		captures.push_back({
			.recordId = recordId,
			.generation = gen,
			.item = item.get(),
			.forceCloud = forceCloud,
		});
	}
	return true;
}

} // namespace

void archiveDeletedMessage(not_null<HistoryItem*> item) {
	if (!IsServerMsgId(item->id)
		|| !item->isRegular()
		|| !isMessageSavable(item)
		|| !isPeerArchiveAllowed(item->history()->peer)) {
		return;
	}
	archiveDeletedMessages({ item });
}

void archiveDeletedMessages(const std::vector<not_null<HistoryItem*>> &items) {
	if (items.empty() || gShuttingDown.load()) {
		return;
	}
	auto captures = std::vector<QueuedItemCapture>();
	auto archivedAny = false;
	{
		std::lock_guard lock(gArchiveMutex);
		const auto db = EnsureDatabaseLocked(true);
		if (!db) {
			return;
		}
		auto tx = Transaction(db);
		if (!tx.active()) {
			return;
		}
		const auto gen = gGeneration.load();
		auto upsertedPeers = base::flat_set<std::pair<ID, ID>>();
		auto markedDialogs = base::flat_set<std::pair<ID, ID>>();
		for (const auto &item : items) {
			if (ArchiveDeletedItemLocked(
					db,
					item,
					gen,
					upsertedPeers,
					markedDialogs,
					captures)) {
				archivedAny = true;
			}
		}
		if (!archivedAny || !tx.commit()) {
			return;
		}
		for (const auto &[uid, did] : markedDialogs) {
			MarkDialogHasDeleted(uid, did);
		}
	}
	for (const auto &capture : captures) {
		AyuArchiveMedia::captureItemMedia(
			capture.recordId,
			capture.generation,
			capture.item,
			capture.forceCloud);
	}
	NotifyChanges();
}

void archiveTtlMedia(not_null<HistoryItem*> item) {
	if (!IsServerMsgId(item->id)
		|| !item->isRegular()
		|| !isMessageSavable(item)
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
			"AND kind IN (0, 1) ORDER BY (kind = 0) DESC, (media_path != '') DESC LIMIT 1;");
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
			UpsertItemPeersLocked(db, userId, item);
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
	if (!IsServerMsgId(item->id)
		|| !item->isRegular()
		|| !isPeerArchiveAllowed(item->history()->peer)) {
		return;
	}
	auto meta = ExtractMediaMeta(item);
	if ((meta.ttlSeconds > 0 || meta.isViewOnce)
		&& !AyuSettings::getInstance().archiveViewOnceMedia()) {
		meta = MediaMeta();
	}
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
		UpsertItemPeersLocked(db, userId, item);
		gen = gGeneration.load();
		recordId = InsertRowLocked(db, EntryKind::Edited, item, meta);
	}

	if (recordId > 0 && meta.kind != MediaKind::None) {
		AyuArchiveMedia::captureItemMedia(recordId, gen, item, false);
	}
	NotifyChanges();
}

void cacheMessageSnapshot(not_null<HistoryItem*> item) {
	if (gShuttingDown.load()
		|| !IsServerMsgId(item->id)
		|| !item->isRegular()
		|| item->isDeleted()
		|| item->isService()
		|| !isMessageSavable(item)
		|| !isPeerArchiveAllowed(item->history()->peer)) {
		return;
	}
	auto meta = ExtractMediaMeta(item);
	if ((meta.ttlSeconds > 0 || meta.isViewOnce)
		&& !AyuSettings::getInstance().archiveViewOnceMedia()) {
		meta = MediaMeta();
	}
	const auto text = item->originalText().text;
	if (text.isEmpty() && meta.kind == MediaKind::None) {
		return;
	}

	const auto peer = item->history()->peer;
	const auto from = item->from();
	const auto serializedText = AyuMapper::serializeTextWithEntities(item);

	auto snapshot = CachedSnapshot();
	snapshot.userId = SessionUserId(&item->history()->session());
	snapshot.dialogId = getDialogIdFromPeer(peer);
	snapshot.peerType = PeerTypeForPeer(peer);
	snapshot.peerTitle = peer->name();
	snapshot.peerUsername = PeerUsernameForPeer(peer);
	snapshot.senderDialogId = getDialogIdFromPeer(from);
	snapshot.senderPeerType = PeerTypeForPeer(from);
	snapshot.senderTitle = from->name();
	snapshot.senderUsername = PeerUsernameForPeer(from);
	snapshot.messageId = item->id.bare;
	snapshot.groupedId = item->groupId().raw();
	snapshot.peerIdRaw = peer->id.value & PeerId::kChatTypeMask;
	snapshot.fromIdRaw = from->id.value & PeerId::kChatTypeMask;
	snapshot.topicId = item->history()->isForum()
		? item->topicRootId().bare
		: ID(0);
	snapshot.sublistPeerId = peer->isSelf()
		? ID(item->sublistPeerId().value)
		: ID(0);
	snapshot.date = item->date();
	snapshot.flags = AyuMapper::mapItemFlagsToMTPFlags(item);
	snapshot.editDate = [&] {
		if (const auto edited = item->Get<HistoryMessageEdited>()) {
			return int(edited->date);
		}
		return int(item->date());
	}();
	snapshot.views = item->viewsCount();
	if (const auto signedInfo = item->Get<HistoryMessageSigned>()) {
		snapshot.postAuthor = signedInfo->author.toStdString();
	}
	snapshot.text = serializedText.first;
	snapshot.textEntities = serializedText.second;
	snapshot.mediaKind = int(meta.kind);
	snapshot.mimeType = meta.mimeType;
	snapshot.fileName = meta.fileName;
	snapshot.mediaWidth = meta.width;
	snapshot.mediaHeight = meta.height;
	snapshot.mediaDuration = meta.durationMs;
	snapshot.mediaSize = meta.size;
	snapshot.ttlSeconds = meta.ttlSeconds;
	snapshot.isViewOnce = meta.isViewOnce;
	snapshot.mediaMetaJson = SerializeMetaJson(meta);
	if (meta.kind != MediaKind::None) {
		snapshot.mediaCacheJson = AyuArchiveMedia::extractMediaCacheJson(item);
	}
	snapshot.updatedAt = base::unixtime::now();

	auto flushNow = false;
	{
		std::lock_guard lock(gPendingMutex);
		if (gPendingSnapshots.size() >= kMaxPendingSnapshots) {
			const auto dropCount = gPendingSnapshots.size()
				- kMaxPendingSnapshots
				+ 1;
			gPendingSnapshots.erase(
				gPendingSnapshots.begin(),
				gPendingSnapshots.begin() + dropCount);
		}
		gPendingSnapshots.push_back(std::move(snapshot));
		flushNow = (gPendingSnapshots.size() >= kSnapshotFlushBatch);
	}

	if (flushNow && !gFlushQueued.exchange(true)) {
		crl::async([] {
			flushCachedSnapshots();
		});
		return;
	}
	if (!gSnapshotFlushScheduled.exchange(true)) {
		base::call_delayed(kSnapshotFlushDelay, [] {
			gSnapshotFlushScheduled.store(false);
			if (!gShuttingDown.load() && !gFlushQueued.exchange(true)) {
				crl::async([] {
					flushCachedSnapshots();
				});
			}
		});
	}
}

void flushCachedSnapshots() {
	auto lastPassSucceeded = false;
	const auto clearQueued = gsl::finally([&] {
		gFlushQueued.store(false);
		if (lastPassSucceeded
			&& !gShuttingDown.load()
			&& HasPendingSnapshots()
			&& !gFlushQueued.exchange(true)) {
			crl::async([] {
				flushCachedSnapshots();
			});
		}
	});
	if (gShuttingDown.load() || !HasPendingSnapshots()) {
		return;
	}
	std::lock_guard lock(gArchiveMutex);
	if (gShuttingDown.load() || !HasPendingSnapshots()) {
		return;
	}
	const auto db = EnsureDatabaseLocked(true);
	if (!db) {
		std::lock_guard pendingLock(gPendingMutex);
		if (gPendingSnapshots.size() > kMaxPendingSnapshots) {
			const auto excess = gPendingSnapshots.size()
				- kMaxPendingSnapshots;
			gPendingSnapshots.erase(
				gPendingSnapshots.begin(),
				gPendingSnapshots.begin() + excess);
		}
		return;
	}
	constexpr auto kMaxFlushPasses = 10;
	for (auto pass = 0; pass < kMaxFlushPasses; ++pass) {
		if (gShuttingDown.load() || !HasPendingSnapshots()) {
			break;
		}
		lastPassSucceeded = FlushPendingSnapshotsLocked(db);
		if (!lastPassSucceeded
			|| PendingSnapshotCount() < kSnapshotFlushBatch) {
			break;
		}
	}
}

namespace {

void PromoteCachedStmtLocked(
		sqlite3 *db,
		not_null<Main::Session*> session,
		sqlite3_stmt *selStmt,
		uint64 gen,
		std::vector<PendingMediaCapture> &toCapture,
		base::flat_set<std::pair<ID, ID>> &markedDialogs,
		int &promotedCount) {
	struct RowToPromote {
		ID userId = 0;
		ID dialogId = 0;
		int peerType = 0;
		int messageId = 0;
		int64 groupedId = 0;
		ID peerIdRaw = 0;
		ID fromIdRaw = 0;
		ID topicId = 0;
		ID sublistPeerId = 0;
		int date = 0;
		int flags = 0;
		int editDate = 0;
		int views = 0;
		std::string postAuthor;
		std::string text;
		std::vector<char> textEntities;
		int mediaKind = 0;
		QString mimeType;
		QString fileName;
		int mediaWidth = 0;
		int mediaHeight = 0;
		int64 mediaDuration = 0;
		int64 mediaSize = 0;
		int ttlSeconds = 0;
		int isViewOnce = 0;
		std::string mediaMetaJson;
		std::string mediaCacheJson;
	};
	auto rows = std::vector<RowToPromote>();
	while (sqlite3_step(selStmt) == SQLITE_ROW) {
		auto r = RowToPromote();
		r.userId = sqlite3_column_int64(selStmt, 0);
		r.dialogId = sqlite3_column_int64(selStmt, 1);
		r.peerType = sqlite3_column_int(selStmt, 2);
		r.messageId = sqlite3_column_int(selStmt, 3);
		r.groupedId = sqlite3_column_int64(selStmt, 4);
		r.peerIdRaw = sqlite3_column_int64(selStmt, 5);
		r.fromIdRaw = sqlite3_column_int64(selStmt, 6);
		r.topicId = sqlite3_column_int64(selStmt, 7);
		r.date = sqlite3_column_int(selStmt, 8);
		r.flags = sqlite3_column_int(selStmt, 9);
		r.editDate = sqlite3_column_int(selStmt, 10);
		r.views = sqlite3_column_int(selStmt, 11);
		r.postAuthor = ReadText(selStmt, 12);
		r.text = ReadText(selStmt, 13);
		r.textEntities = ReadBlob(selStmt, 14);
		r.mediaKind = sqlite3_column_int(selStmt, 15);
		r.mimeType = ReadQString(selStmt, 16);
		r.fileName = ReadQString(selStmt, 17);
		r.mediaWidth = sqlite3_column_int(selStmt, 18);
		r.mediaHeight = sqlite3_column_int(selStmt, 19);
		r.mediaDuration = sqlite3_column_int64(selStmt, 20);
		r.mediaSize = sqlite3_column_int64(selStmt, 21);
		r.ttlSeconds = sqlite3_column_int(selStmt, 22);
		r.isViewOnce = sqlite3_column_int(selStmt, 23);
		r.mediaMetaJson = ReadText(selStmt, 24);
		r.mediaCacheJson = ReadText(selStmt, 25);
		r.sublistPeerId = sqlite3_column_int64(selStmt, 26);
		rows.push_back(std::move(r));
	}
	if (rows.empty()) {
		return;
	}

	Statement exists(
		db,
		"SELECT id, kind, media_path FROM archived_messages "
		"WHERE user_id = ?1 AND dialog_id = ?2 AND message_id = ?3 "
		"AND kind IN (0, 1) ORDER BY (kind = 0) DESC, (media_path != '') DESC LIMIT 1;");
	Statement upgrade(
		db,
		"UPDATE archived_messages SET kind = 0, entity_create_date = ?1 "
		"WHERE id = ?2;");
	Statement ins(
		db,
		"INSERT INTO archived_messages ("
		"kind, user_id, dialog_id, grouped_id, peer_id, from_id, topic_id, "
		"message_id, date, flags, edit_date, views, post_author, "
		"entity_create_date, text, text_entities, media_kind, media_path, "
		"thumb_path, mime_type, file_name, media_width, media_height, "
		"media_duration, media_size, ttl_seconds, is_view_once, media_meta, "
		"sublist_peer_id"
		") VALUES ("
		"?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, "
		"?15, ?16, ?17, '', '', ?18, ?19, ?20, ?21, ?22, ?23, ?24, ?25, ?26, ?27);");
	Statement del(
		db,
		"DELETE FROM cached_messages "
		"WHERE user_id = ?1 AND dialog_id = ?2 AND message_id = ?3;");
	if (!exists.valid() || !upgrade.valid() || !ins.valid() || !del.valid()) {
		return;
	}

	const auto now = base::unixtime::now();
	const auto allowViewOnce = AyuSettings::getInstance().archiveViewOnceMedia();
	for (const auto &r : rows) {
		auto effectivePeerType = r.peerType;
		if (effectivePeerType == 2 && r.dialogId < 0) {
			if (const auto channel = session->data().channelLoaded(
					ChannelId(uint64(-r.dialogId)))) {
				if (channel->isMegagroup()) {
					effectivePeerType = 3;
				}
			}
		}
		if (!IsPeerTypeArchiveAllowed(effectivePeerType)) {
			sqlite3_reset(del.get());
			sqlite3_clear_bindings(del.get());
			sqlite3_bind_int64(del.get(), 1, r.userId);
			sqlite3_bind_int64(del.get(), 2, r.dialogId);
			sqlite3_bind_int(del.get(), 3, r.messageId);
			sqlite3_step(del.get());
			continue;
		}
		const auto isViewOnceMedia = (r.ttlSeconds > 0 || r.isViewOnce != 0);
		const auto stripMedia = isViewOnceMedia && !allowViewOnce;

		sqlite3_reset(exists.get());
		sqlite3_clear_bindings(exists.get());
		sqlite3_bind_int64(exists.get(), 1, r.userId);
		sqlite3_bind_int64(exists.get(), 2, r.dialogId);
		sqlite3_bind_int(exists.get(), 3, r.messageId);
		if (sqlite3_step(exists.get()) == SQLITE_ROW) {
			const auto existingId = sqlite3_column_int64(exists.get(), 0);
			const auto existingKind = sqlite3_column_int(exists.get(), 1);
			const auto existingPath = ReadText(exists.get(), 2);
			if (existingKind == int(EntryKind::ViewOnce)) {
				sqlite3_reset(upgrade.get());
				sqlite3_clear_bindings(upgrade.get());
				sqlite3_bind_int(upgrade.get(), 1, now);
				sqlite3_bind_int64(upgrade.get(), 2, existingId);
				if (sqlite3_step(upgrade.get()) != SQLITE_DONE) {
					continue;
				}
				++promotedCount;
				markedDialogs.emplace(r.userId, r.dialogId);
				if (existingPath.empty()
					&& !stripMedia
					&& r.mediaKind != int(MediaKind::None)
					&& !r.mediaCacheJson.empty()) {
					toCapture.push_back({
						.recordId = existingId,
						.userId = r.userId,
						.generation = gen,
						.dialogGeneration = DialogGenerationLocked(
							r.userId,
							r.dialogId),
						.dialogId = r.dialogId,
						.meta = DeserializeMetaJson(r.mediaMetaJson),
						.mediaCacheJson = r.mediaCacheJson,
					});
				}
			}
			sqlite3_reset(del.get());
			sqlite3_clear_bindings(del.get());
			sqlite3_bind_int64(del.get(), 1, r.userId);
			sqlite3_bind_int64(del.get(), 2, r.dialogId);
			sqlite3_bind_int(del.get(), 3, r.messageId);
			sqlite3_step(del.get());
			continue;
		}
		if (stripMedia && r.text.empty()) {
			sqlite3_reset(del.get());
			sqlite3_clear_bindings(del.get());
			sqlite3_bind_int64(del.get(), 1, r.userId);
			sqlite3_bind_int64(del.get(), 2, r.dialogId);
			sqlite3_bind_int(del.get(), 3, r.messageId);
			sqlite3_step(del.get());
			continue;
		}

		sqlite3_reset(ins.get());
		sqlite3_clear_bindings(ins.get());
		sqlite3_bind_int(ins.get(), 1, int(EntryKind::Deleted));
		sqlite3_bind_int64(ins.get(), 2, r.userId);
		sqlite3_bind_int64(ins.get(), 3, r.dialogId);
		sqlite3_bind_int64(ins.get(), 4, r.groupedId);
		sqlite3_bind_int64(ins.get(), 5, r.peerIdRaw);
		sqlite3_bind_int64(ins.get(), 6, r.fromIdRaw);
		sqlite3_bind_int64(ins.get(), 7, r.topicId);
		sqlite3_bind_int(ins.get(), 8, r.messageId);
		sqlite3_bind_int(ins.get(), 9, r.date);
		sqlite3_bind_int(ins.get(), 10, r.flags);
		sqlite3_bind_int(ins.get(), 11, r.editDate);
		sqlite3_bind_int(ins.get(), 12, r.views);
		BindText(ins.get(), 13, r.postAuthor);
		sqlite3_bind_int(ins.get(), 14, now);
		BindText(ins.get(), 15, r.text);
		BindBlob(ins.get(), 16, r.textEntities);
		sqlite3_bind_int(
			ins.get(),
			17,
			stripMedia ? int(MediaKind::None) : r.mediaKind);
		BindQString(ins.get(), 18, stripMedia ? QString() : r.mimeType);
		BindQString(ins.get(), 19, stripMedia ? QString() : r.fileName);
		sqlite3_bind_int(ins.get(), 20, stripMedia ? 0 : r.mediaWidth);
		sqlite3_bind_int(ins.get(), 21, stripMedia ? 0 : r.mediaHeight);
		sqlite3_bind_int64(ins.get(), 22, stripMedia ? int64(0) : r.mediaDuration);
		sqlite3_bind_int64(ins.get(), 23, stripMedia ? int64(0) : r.mediaSize);
		sqlite3_bind_int(ins.get(), 24, stripMedia ? 0 : r.ttlSeconds);
		sqlite3_bind_int(ins.get(), 25, stripMedia ? 0 : r.isViewOnce);
		BindText(ins.get(), 26, stripMedia ? std::string() : r.mediaMetaJson);
		sqlite3_bind_int64(ins.get(), 27, r.sublistPeerId);
		if (sqlite3_step(ins.get()) == SQLITE_DONE) {
			const auto recordId = sqlite3_last_insert_rowid(db);
			++promotedCount;
			markedDialogs.emplace(r.userId, r.dialogId);
			if (recordId > 0
				&& !stripMedia
				&& r.mediaKind != int(MediaKind::None)
				&& !r.mediaCacheJson.empty()) {
				toCapture.push_back({
					.recordId = recordId,
					.userId = r.userId,
					.generation = gen,
					.dialogGeneration = DialogGenerationLocked(
						r.userId,
						r.dialogId),
					.dialogId = r.dialogId,
					.meta = DeserializeMetaJson(r.mediaMetaJson),
					.mediaCacheJson = r.mediaCacheJson,
				});
			}
			sqlite3_reset(del.get());
			sqlite3_clear_bindings(del.get());
			sqlite3_bind_int64(del.get(), 1, r.userId);
			sqlite3_bind_int64(del.get(), 2, r.dialogId);
			sqlite3_bind_int(del.get(), 3, r.messageId);
			sqlite3_step(del.get());
		}
	}
}

void DispatchPendingCaptures(
		not_null<Main::Session*> session,
		std::vector<PendingMediaCapture> &&toCapture,
		int promotedCount) {
	if (!toCapture.empty() && !gShuttingDown.load()) {
		crl::on_main(session, [session, list = std::move(toCapture)]() mutable {
			auto validEntries = std::vector<PendingMediaCapture>();
			validEntries.reserve(list.size());
			{
				std::lock_guard lock(gArchiveMutex);
				if (gShuttingDown.load()) {
					return;
				}
				const auto db = EnsureDatabaseLocked(false);
				if (!db) {
					return;
				}
				const auto currentGen = gGeneration.load();
				Statement exists(
					db,
					"SELECT 1 FROM archived_messages "
					"WHERE id = ?1 LIMIT 1;");
				if (!exists.valid()) {
					return;
				}
				for (auto &entry : list) {
					if (entry.generation != currentGen
						|| entry.dialogGeneration != DialogGenerationLocked(
							entry.userId,
							entry.dialogId)) {
						continue;
					}
					sqlite3_reset(exists.get());
					sqlite3_clear_bindings(exists.get());
					sqlite3_bind_int64(exists.get(), 1, entry.recordId);
					if (sqlite3_step(exists.get()) == SQLITE_ROW) {
						validEntries.push_back(std::move(entry));
					}
				}
			}
			for (const auto &entry : validEntries) {
				AyuArchiveMedia::captureFromCachedMeta(
					entry.recordId,
					entry.generation,
					session,
					entry.dialogId,
					entry.meta,
					entry.mediaCacheJson);
			}
		});
	}
	if (promotedCount > 0) {
		NotifyChanges();
	}
}

} // namespace

void promoteCachedNonChannelMessages(
		not_null<Main::Session*> session,
		const std::vector<MsgId> &messageIds) {
	if (!AyuSettings::getInstance().saveDeletedMessages()
		|| messageIds.empty()) {
		return;
	}
	const auto userId = SessionUserId(session);
	auto toCapture = std::vector<PendingMediaCapture>();
	auto promotedCount = 0;
	{
		std::lock_guard lock(gArchiveMutex);
		const auto db = EnsureDatabaseLocked(HasPendingSnapshots());
		if (!db) {
			return;
		}
		FlushPendingSnapshotsLocked(db);
		const auto gen = gGeneration.load();
		const auto sql = std::string("SELECT ")
			+ kSelectCachedColumns
			+ " FROM cached_messages "
			  "WHERE user_id = ?1 AND message_id = ?2 AND peer_type IN (0, 1);";
		Statement sel(db, sql.c_str());
		if (!sel.valid()) {
			return;
		}
		auto tx = Transaction(db);
		if (!tx.active()) {
			return;
		}
		auto markedDialogs = base::flat_set<std::pair<ID, ID>>();
		for (const auto msgId : messageIds) {
			if (!IsServerMsgId(msgId)) {
				continue;
			}
			sqlite3_reset(sel.get());
			sqlite3_clear_bindings(sel.get());
			sqlite3_bind_int64(sel.get(), 1, userId);
			sqlite3_bind_int(sel.get(), 2, msgId.bare);
			PromoteCachedStmtLocked(
				db,
				session,
				sel.get(),
				gen,
				toCapture,
				markedDialogs,
				promotedCount);
		}
		if (!tx.commit()) {
			return;
		}
		for (const auto &[uid, did] : markedDialogs) {
			MarkDialogHasDeleted(uid, did);
		}
	}
	DispatchPendingCaptures(session, std::move(toCapture), promotedCount);
}

void promoteCachedChannelMessages(
		not_null<Main::Session*> session,
		ID dialogId,
		const std::vector<MsgId> &messageIds) {
	if (!AyuSettings::getInstance().saveDeletedMessages()
		|| messageIds.empty()) {
		return;
	}
	const auto userId = SessionUserId(session);
	auto toCapture = std::vector<PendingMediaCapture>();
	auto promotedCount = 0;
	{
		std::lock_guard lock(gArchiveMutex);
		const auto hasPendingForDialog = HasPendingSnapshotsForDialog(
			userId,
			dialogId);
		const auto db = EnsureDatabaseLocked(hasPendingForDialog);
		if (!db) {
			return;
		}
		if (hasPendingForDialog) {
			FlushPendingSnapshotsLocked(db);
		}
		const auto gen = gGeneration.load();
		const auto sql = std::string("SELECT ")
			+ kSelectCachedColumns
			+ " FROM cached_messages "
			  "WHERE user_id = ?1 AND dialog_id = ?2 AND message_id = ?3;";
		Statement sel(db, sql.c_str());
		if (!sel.valid()) {
			return;
		}
		auto tx = Transaction(db);
		if (!tx.active()) {
			return;
		}
		auto markedDialogs = base::flat_set<std::pair<ID, ID>>();
		for (const auto msgId : messageIds) {
			if (!IsServerMsgId(msgId)) {
				continue;
			}
			sqlite3_reset(sel.get());
			sqlite3_clear_bindings(sel.get());
			sqlite3_bind_int64(sel.get(), 1, userId);
			sqlite3_bind_int64(sel.get(), 2, dialogId);
			sqlite3_bind_int(sel.get(), 3, msgId.bare);
			PromoteCachedStmtLocked(
				db,
				session,
				sel.get(),
				gen,
				toCapture,
				markedDialogs,
				promotedCount);
		}
		if (!tx.commit()) {
			return;
		}
		for (const auto &[uid, did] : markedDialogs) {
			MarkDialogHasDeleted(uid, did);
		}
	}
	DispatchPendingCaptures(session, std::move(toCapture), promotedCount);
}

void promoteCachedUpTill(
		not_null<Main::Session*> session,
		ID dialogId,
		MsgId availableMinId) {
	if (!AyuSettings::getInstance().saveDeletedMessages()
		|| availableMinId <= 0) {
		return;
	}
	const auto userId = SessionUserId(session);
	auto toCapture = std::vector<PendingMediaCapture>();
	auto promotedCount = 0;
	{
		std::lock_guard lock(gArchiveMutex);
		const auto hasPendingForDialog = HasPendingSnapshotsForDialog(
			userId,
			dialogId);
		const auto db = EnsureDatabaseLocked(hasPendingForDialog);
		if (!db) {
			return;
		}
		if (hasPendingForDialog) {
			FlushPendingSnapshotsLocked(db);
		}
		const auto gen = gGeneration.load();
		const auto sql = std::string("SELECT ")
			+ kSelectCachedColumns
			+ " FROM cached_messages "
			  "WHERE user_id = ?1 AND dialog_id = ?2 AND message_id <= ?3;";
		Statement sel(db, sql.c_str());
		if (!sel.valid()) {
			return;
		}
		sqlite3_bind_int64(sel.get(), 1, userId);
		sqlite3_bind_int64(sel.get(), 2, dialogId);
		sqlite3_bind_int(sel.get(), 3, availableMinId.bare);
		auto tx = Transaction(db);
		if (!tx.active()) {
			return;
		}
		auto markedDialogs = base::flat_set<std::pair<ID, ID>>();
		PromoteCachedStmtLocked(
			db,
			session,
			sel.get(),
			gen,
			toCapture,
			markedDialogs,
			promotedCount);
		if (!tx.commit()) {
			return;
		}
		for (const auto &[uid, did] : markedDialogs) {
			MarkDialogHasDeleted(uid, did);
		}
	}
	DispatchPendingCaptures(session, std::move(toCapture), promotedCount);
}

void promoteMissingCachedInRange(
		not_null<Main::Session*> session,
		PeerId peerId,
		ID dialogId,
		ID minMsgId,
		ID maxMsgId,
		const std::vector<MsgId> &liveIds) {
	if (!AyuSettings::getInstance().saveDeletedMessages()
		|| gShuttingDown.load()) {
		return;
	}
	auto liveSet = base::flat_set<int>();
	liveSet.reserve(liveIds.size());
	for (const auto id : liveIds) {
		liveSet.emplace(id.bare);
	}

	const auto userId = SessionUserId(session);
	auto toCapture = std::vector<PendingMediaCapture>();
	auto promotedCount = 0;
	{
		std::lock_guard lock(gArchiveMutex);
		const auto hasPendingForDialog = HasPendingSnapshotsForDialog(
			userId,
			dialogId);
		const auto db = EnsureDatabaseLocked(hasPendingForDialog);
		if (!db) {
			return;
		}
		if (hasPendingForDialog) {
			FlushPendingSnapshotsLocked(db);
		}

		auto missingIds = std::vector<MsgId>();
		{
			Statement selIds(
				db,
				"SELECT message_id FROM cached_messages "
				"WHERE user_id = ?1 AND dialog_id = ?2 "
				"AND message_id >= ?3 AND (message_id <= ?4 OR ?4 = 0);");
			if (!selIds.valid()) {
				return;
			}
			sqlite3_bind_int64(selIds.get(), 1, userId);
			sqlite3_bind_int64(selIds.get(), 2, dialogId);
			sqlite3_bind_int64(selIds.get(), 3, std::max<ID>(1, minMsgId));
			sqlite3_bind_int64(selIds.get(), 4, maxMsgId);
			while (sqlite3_step(selIds.get()) == SQLITE_ROW) {
				const auto msgId = MsgId(sqlite3_column_int(selIds.get(), 0));
				if (!IsServerMsgId(msgId) || liveSet.contains(msgId.bare)) {
					continue;
				}
				if (peerId) {
					if (const auto live = session->data().message(peerId, msgId)) {
						if (!live->isDeleted()) {
							continue;
						}
					}
				}
				missingIds.push_back(msgId);
			}
		}
		if (missingIds.empty()) {
			return;
		}

		const auto gen = gGeneration.load();
		const auto sql = std::string("SELECT ")
			+ kSelectCachedColumns
			+ " FROM cached_messages "
			  "WHERE user_id = ?1 AND dialog_id = ?2 AND message_id = ?3;";
		Statement sel(db, sql.c_str());
		if (!sel.valid()) {
			return;
		}
		auto tx = Transaction(db);
		if (!tx.active()) {
			return;
		}
		auto markedDialogs = base::flat_set<std::pair<ID, ID>>();
		for (const auto msgId : missingIds) {
			sqlite3_reset(sel.get());
			sqlite3_clear_bindings(sel.get());
			sqlite3_bind_int64(sel.get(), 1, userId);
			sqlite3_bind_int64(sel.get(), 2, dialogId);
			sqlite3_bind_int(sel.get(), 3, msgId.bare);
			PromoteCachedStmtLocked(
				db,
				session,
				sel.get(),
				gen,
				toCapture,
				markedDialogs,
				promotedCount);
		}
		if (!tx.commit()) {
			return;
		}
		for (const auto &[uid, did] : markedDialogs) {
			MarkDialogHasDeleted(uid, did);
		}
	}
	DispatchPendingCaptures(session, std::move(toCapture), promotedCount);
}

void removeFalseDeletedForLiveIds(
		ID userId,
		ID dialogId,
		const std::vector<MsgId> &liveIds) {
	if (liveIds.empty() || !mayHaveDeletedMessages(userId, dialogId)) {
		return;
	}
	auto removedCount = 0;
	auto deletedRecordIds = std::vector<ID>();
	{
		std::lock_guard lock(gArchiveMutex);
		const auto db = EnsureDatabaseLocked(false);
		if (!db) {
			return;
		}
		{
			Statement hasAny(
				db,
				"SELECT 1 FROM archived_messages "
				"WHERE user_id = ?1 AND dialog_id = ?2 AND kind = 0 LIMIT 1;");
			if (!hasAny.valid()) {
				return;
			}
			sqlite3_bind_int64(hasAny.get(), 1, userId);
			sqlite3_bind_int64(hasAny.get(), 2, dialogId);
			if (sqlite3_step(hasAny.get()) != SQLITE_ROW) {
				return;
			}
		}

		auto paths = std::vector<QString>();
		auto tx = Transaction(db);
		if (!tx.active()) {
			return;
		}
		Statement sel(
			db,
			"SELECT id, media_path, thumb_path FROM archived_messages "
			"WHERE user_id = ?1 AND dialog_id = ?2 AND message_id = ?3 "
			"AND kind = 0;");
		Statement del(
			db,
			"DELETE FROM archived_messages "
			"WHERE user_id = ?1 AND dialog_id = ?2 AND message_id = ?3 "
			"AND kind = 0;");
		if (sel.valid() && del.valid()) {
			for (const auto msgId : liveIds) {
				if (!IsServerMsgId(msgId)) {
					continue;
				}
				sqlite3_reset(sel.get());
				sqlite3_clear_bindings(sel.get());
				sqlite3_bind_int64(sel.get(), 1, userId);
				sqlite3_bind_int64(sel.get(), 2, dialogId);
				sqlite3_bind_int64(sel.get(), 3, msgId.bare);
				while (sqlite3_step(sel.get()) == SQLITE_ROW) {
					deletedRecordIds.push_back(sqlite3_column_int64(sel.get(), 0));
					paths.push_back(ReadQString(sel.get(), 1));
					paths.push_back(ReadQString(sel.get(), 2));
				}

				sqlite3_reset(del.get());
				sqlite3_clear_bindings(del.get());
				sqlite3_bind_int64(del.get(), 1, userId);
				sqlite3_bind_int64(del.get(), 2, dialogId);
				sqlite3_bind_int64(del.get(), 3, msgId.bare);
				if (sqlite3_step(del.get()) == SQLITE_DONE) {
					removedCount += sqlite3_changes(db);
				}
			}
		}
		if (!tx.commit()) {
			return;
		}
		if (removedCount > 0) {
			RemoveUnreferencedFilesLocked(db, paths);
			PruneEmptyPeerLocked(db, userId, dialogId);
			RefreshDialogHasDeletedLocked(db, userId, dialogId);
		}
	}
	for (const auto recordId : deletedRecordIds) {
		AyuArchiveMedia::cancelForRecord(recordId);
	}
	if (removedCount > 0) {
		NotifyChanges();
	}
}

void discardCachedMessages(
		ID userId,
		ID dialogId,
		const std::vector<MsgId> &messageIds) {
	if (messageIds.empty() || gShuttingDown.load()) {
		return;
	}
	auto idSet = base::flat_set<int>();
	idSet.reserve(messageIds.size());
	for (const auto msgId : messageIds) {
		if (IsServerMsgId(msgId)) {
			idSet.emplace(msgId.bare);
		}
	}
	if (idSet.empty()) {
		return;
	}
	std::lock_guard lock(gArchiveMutex);
	{
		std::lock_guard pendingLock(gPendingMutex);
		std::erase_if(gPendingSnapshots, [&](const CachedSnapshot &s) {
			return (s.userId == userId)
				&& (s.dialogId == dialogId)
				&& idSet.contains(s.messageId);
		});
	}
	const auto db = EnsureDatabaseLocked(false);
	if (!db) {
		return;
	}
	auto tx = Transaction(db);
	if (!tx.active()) {
		return;
	}
	Statement del(
		db,
		"DELETE FROM cached_messages "
		"WHERE user_id = ?1 AND dialog_id = ?2 AND message_id = ?3;");
	if (!del.valid()) {
		return;
	}
	for (const auto msgId : idSet) {
		sqlite3_reset(del.get());
		sqlite3_clear_bindings(del.get());
		sqlite3_bind_int64(del.get(), 1, userId);
		sqlite3_bind_int64(del.get(), 2, dialogId);
		sqlite3_bind_int(del.get(), 3, msgId);
		sqlite3_step(del.get());
	}
	if (!tx.commit()) {
		return;
	}
}

void discardCachedMessagesByDates(
		ID userId,
		ID dialogId,
		int minDate,
		int maxDate) {
	if (gShuttingDown.load()) {
		return;
	}
	std::lock_guard lock(gArchiveMutex);
	{
		std::lock_guard pendingLock(gPendingMutex);
		std::erase_if(gPendingSnapshots, [&](const CachedSnapshot &s) {
			return (s.userId == userId)
				&& (s.dialogId == dialogId)
				&& (s.date > minDate)
				&& (s.date < maxDate);
		});
	}
	const auto db = EnsureDatabaseLocked(false);
	if (!db) {
		return;
	}
	Statement del(
		db,
		"DELETE FROM cached_messages "
		"WHERE user_id = ?1 AND dialog_id = ?2 "
		"AND date > ?3 AND date < ?4;");
	if (del.valid()) {
		sqlite3_bind_int64(del.get(), 1, userId);
		sqlite3_bind_int64(del.get(), 2, dialogId);
		sqlite3_bind_int(del.get(), 3, minDate);
		sqlite3_bind_int(del.get(), 4, maxDate);
		sqlite3_step(del.get());
	}
}

void discardCachedDialog(ID userId, ID dialogId) {
	if (gShuttingDown.load()) {
		return;
	}
	std::lock_guard lock(gArchiveMutex);
	{
		std::lock_guard pendingLock(gPendingMutex);
		std::erase_if(gPendingSnapshots, [&](const CachedSnapshot &s) {
			return (s.userId == userId) && (s.dialogId == dialogId);
		});
	}
	const auto db = EnsureDatabaseLocked(false);
	if (!db) {
		return;
	}
	Statement del(
		db,
		"DELETE FROM cached_messages "
		"WHERE user_id = ?1 AND dialog_id = ?2;");
	if (del.valid()) {
		sqlite3_bind_int64(del.get(), 1, userId);
		sqlite3_bind_int64(del.get(), 2, dialogId);
		sqlite3_step(del.get());
	}
}

QString getPeerTitle(ID userId, ID dialogId) {
	std::lock_guard lock(gArchiveMutex);
	const auto db = EnsureDatabaseLocked(false);
	if (!db) {
		return {};
	}
	Statement stmt(
		db,
		"SELECT title, username FROM peers "
		"WHERE user_id = ?1 AND dialog_id = ?2 LIMIT 1;");
	if (!stmt.valid()) {
		return {};
	}
	sqlite3_bind_int64(stmt.get(), 1, userId);
	sqlite3_bind_int64(stmt.get(), 2, dialogId);
	if (sqlite3_step(stmt.get()) == SQLITE_ROW) {
		const auto title = ReadQString(stmt.get(), 0);
		if (!title.isEmpty()) {
			return title;
		}
		const auto username = ReadQString(stmt.get(), 1);
		if (!username.isEmpty()) {
			return u"@"_q + username;
		}
	}
	return {};
}

void updateMediaPaths(
		ID recordId,
		uint64 expectedGeneration,
		const QString &mediaRelPath,
		int64 mediaSize,
		const QString &thumbRelPath) {
	auto deleteNewMedia = QString();
	auto deleteNewThumb = QString();
	auto updated = false;

	{
		std::lock_guard lock(gArchiveMutex);
		if (gShuttingDown.load() || expectedGeneration != gGeneration.load()) {
			deleteNewMedia = mediaRelPath;
			deleteNewThumb = thumbRelPath;
		} else if (const auto db = EnsureDatabaseLocked(false)) {
			Statement exists(
				db,
				"SELECT media_path, thumb_path FROM archived_messages "
				"WHERE id = ?1 LIMIT 1;");
			if (!exists.valid()) {
				auto obsolete = std::vector<QString>();
				if (!mediaRelPath.isEmpty()) {
					obsolete.push_back(mediaRelPath);
				}
				if (!thumbRelPath.isEmpty()) {
					obsolete.push_back(thumbRelPath);
				}
				RemoveUnreferencedFilesLocked(db, obsolete);
			} else {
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
					auto obsolete = std::vector<QString>();
					if (updated) {
						if (!mediaRelPath.isEmpty()
							&& !currentMedia.isEmpty()
							&& currentMedia != mediaRelPath) {
							obsolete.push_back(currentMedia);
						}
						if (!thumbRelPath.isEmpty()
							&& !currentThumb.isEmpty()
							&& currentThumb != thumbRelPath) {
							obsolete.push_back(currentThumb);
						}
					} else {
						if (!mediaRelPath.isEmpty()
							&& mediaRelPath != currentMedia) {
							obsolete.push_back(mediaRelPath);
						}
						if (!thumbRelPath.isEmpty()
							&& thumbRelPath != currentThumb) {
							obsolete.push_back(thumbRelPath);
						}
					}
					if (!obsolete.empty()) {
						RemoveUnreferencedFilesLocked(db, obsolete);
					}
				} else {
					deleteNewMedia = mediaRelPath;
					deleteNewThumb = thumbRelPath;
				}
			}
		} else {
			deleteNewMedia = mediaRelPath;
			deleteNewThumb = thumbRelPath;
		}
	}

	RemoveOrphanedMediaFile(deleteNewMedia);
	RemoveOrphanedMediaFile(deleteNewThumb);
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
		ID topicId,
		ID sublistPeerId) {
	if (!mayHaveDeletedMessages(userId, dialogId)) {
		return {};
	}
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
		"WHERE user_id = ?1 AND dialog_id = ?2 AND kind = 0 "
		"AND (topic_id = ?5 OR ?5 = 0) "
		"AND (?6 = 0 OR sublist_peer_id = ?6 OR (sublist_peer_id = 0 AND ?6 = ?1)) "
		"AND message_id >= ?3 AND (message_id <= ?4 OR ?4 = 0) "
		"ORDER BY message_id ASC, (media_path != '') DESC, (thumb_path != '') DESC;");
	if (!stmt.valid()) {
		return {};
	}
	sqlite3_bind_int64(stmt.get(), 1, userId);
	sqlite3_bind_int64(stmt.get(), 2, dialogId);
	sqlite3_bind_int64(stmt.get(), 3, minMsgId);
	sqlite3_bind_int64(stmt.get(), 4, maxMsgId);
	sqlite3_bind_int64(stmt.get(), 5, topicId);
	sqlite3_bind_int64(stmt.get(), 6, sublistPeerId);

	auto result = std::vector<AyuMessageBase>();
	while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
		result.push_back(ReadMessageRow(stmt.get()));
	}
	return result;
}

int countDeletedMessages(
		ID userId,
		ID dialogId,
		ID topicId,
		ID sublistPeerId) {
	if (!mayHaveDeletedMessages(userId, dialogId)) {
		return 0;
	}
	std::lock_guard lock(gArchiveMutex);
	const auto db = EnsureDatabaseLocked(false);
	if (!db) {
		return 0;
	}
	Statement stmt(
		db,
		"SELECT COUNT(DISTINCT message_id) FROM archived_messages "
		"WHERE user_id = ?1 AND dialog_id = ?2 AND kind = 0 "
		"AND (topic_id = ?3 OR ?3 = 0) "
		"AND (?4 = 0 OR sublist_peer_id = ?4 OR (sublist_peer_id = 0 AND ?4 = ?1));");
	if (!stmt.valid()) {
		return 0;
	}
	sqlite3_bind_int64(stmt.get(), 1, userId);
	sqlite3_bind_int64(stmt.get(), 2, dialogId);
	sqlite3_bind_int64(stmt.get(), 3, topicId);
	sqlite3_bind_int64(stmt.get(), 4, sublistPeerId);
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

bool mayHaveDeletedMessages(ID userId, ID dialogId) {
	if (gShuttingDown.load()) {
		return false;
	}
	{
		std::lock_guard lock(gDeletedDialogsMutex);
		if (gDeletedDialogsLoaded) {
			return gDeletedDialogs.contains({ userId, dialogId });
		}
	}
	std::lock_guard archiveLock(gArchiveMutex);
	if (gShuttingDown.load()) {
		return false;
	}
	{
		std::lock_guard lock(gDeletedDialogsMutex);
		if (gDeletedDialogsLoaded) {
			return gDeletedDialogs.contains({ userId, dialogId });
		}
	}
	if (!QFile::exists(DatabaseFilePath())) {
		std::lock_guard lock(gDeletedDialogsMutex);
		gDeletedDialogs.clear();
		gDeletedDialogsLoaded = true;
		return false;
	}
	const auto db = EnsureDatabaseLocked(false);
	if (!db) {
		return true;
	}
	Statement stmt(
		db,
		"SELECT DISTINCT user_id, dialog_id FROM archived_messages "
		"WHERE kind = 0;");
	if (!stmt.valid()) {
		return true;
	}
	auto loaded = base::flat_set<std::pair<ID, ID>>();
	auto rc = SQLITE_OK;
	while ((rc = sqlite3_step(stmt.get())) == SQLITE_ROW) {
		loaded.emplace(
			sqlite3_column_int64(stmt.get(), 0),
			sqlite3_column_int64(stmt.get(), 1));
	}
	if (rc != SQLITE_DONE) {
		return true;
	}
	std::lock_guard lock(gDeletedDialogsMutex);
	gDeletedDialogs = std::move(loaded);
	gDeletedDialogsLoaded = true;
	return gDeletedDialogs.contains({ userId, dialogId });
}

bool hasDeletedMessages(ID userId, ID dialogId, ID topicId) {
	if (!mayHaveDeletedMessages(userId, dialogId)) {
		return false;
	}
	std::lock_guard lock(gArchiveMutex);
	const auto db = EnsureDatabaseLocked(false);
	if (!db) {
		return false;
	}
	Statement stmt(
		db,
		"SELECT 1 FROM archived_messages "
		"WHERE user_id = ?1 AND dialog_id = ?2 AND kind = 0 "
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
			"SUM(CASE WHEN m.kind IN (0, 1) AND (m.is_view_once != 0 OR m.ttl_seconds > 0) THEN 1 ELSE 0 END), "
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
	auto deletedRecordIds = std::vector<ID>();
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
				"SELECT id, media_path, thumb_path FROM archived_messages "
				"WHERE user_id = ?1 AND dialog_id = ?2 AND message_id = ?3 "
				"AND kind IN (0, 1);");
			if (sel.valid()) {
				sqlite3_bind_int64(sel.get(), 1, userId);
				sqlite3_bind_int64(sel.get(), 2, dialogId);
				sqlite3_bind_int64(sel.get(), 3, messageId);
				while (sqlite3_step(sel.get()) == SQLITE_ROW) {
					deletedRecordIds.push_back(sqlite3_column_int64(sel.get(), 0));
					paths.push_back(ReadQString(sel.get(), 1));
					paths.push_back(ReadQString(sel.get(), 2));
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
		{
			std::lock_guard pendingLock(gPendingMutex);
			std::erase_if(gPendingSnapshots, [&](const CachedSnapshot &s) {
				return (s.userId == userId)
					&& (s.dialogId == dialogId)
					&& (s.messageId == messageId);
			});
		}
		Statement delCached(
			db,
			"DELETE FROM cached_messages "
			"WHERE user_id = ?1 AND dialog_id = ?2 AND message_id = ?3;");
		if (delCached.valid()) {
			sqlite3_bind_int64(delCached.get(), 1, userId);
			sqlite3_bind_int64(delCached.get(), 2, dialogId);
			sqlite3_bind_int64(delCached.get(), 3, messageId);
			sqlite3_step(delCached.get());
		}
		RemoveUnreferencedFilesLocked(db, paths);
		PruneEmptyPeerLocked(db, userId, dialogId);
		RefreshDialogHasDeletedLocked(db, userId, dialogId);
	}
	for (const auto recordId : deletedRecordIds) {
		AyuArchiveMedia::cancelForRecord(recordId);
	}
	NotifyChanges();
}

void removeEditedMessage(ID fakeId) {
	AyuArchiveMedia::cancelForRecord(fakeId);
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
	auto deletedRecordIds = std::vector<ID>();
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
				"SELECT id, media_path, thumb_path FROM archived_messages "
				"WHERE user_id = ?1 AND dialog_id = ?2 AND kind IN (0, 1) "
				"AND (topic_id = ?3 OR ?3 = 0);");
			if (sel.valid()) {
				sqlite3_bind_int64(sel.get(), 1, userId);
				sqlite3_bind_int64(sel.get(), 2, dialogId);
				sqlite3_bind_int64(sel.get(), 3, topicId);
				while (sqlite3_step(sel.get()) == SQLITE_ROW) {
					deletedRecordIds.push_back(sqlite3_column_int64(sel.get(), 0));
					paths.push_back(ReadQString(sel.get(), 1));
					paths.push_back(ReadQString(sel.get(), 2));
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
		{
			std::lock_guard pendingLock(gPendingMutex);
			std::erase_if(gPendingSnapshots, [&](const CachedSnapshot &s) {
				return (s.userId == userId)
					&& (s.dialogId == dialogId)
					&& (topicId == 0 || s.topicId == topicId);
			});
		}
		Statement delCached(
			db,
			"DELETE FROM cached_messages "
			"WHERE user_id = ?1 AND dialog_id = ?2 "
			"AND (topic_id = ?3 OR ?3 = 0);");
		if (delCached.valid()) {
			sqlite3_bind_int64(delCached.get(), 1, userId);
			sqlite3_bind_int64(delCached.get(), 2, dialogId);
			sqlite3_bind_int64(delCached.get(), 3, topicId);
			sqlite3_step(delCached.get());
		}
		RemoveUnreferencedFilesLocked(db, paths);
		PruneEmptyPeerLocked(db, userId, dialogId);
		RefreshDialogHasDeletedLocked(db, userId, dialogId);
	}
	for (const auto recordId : deletedRecordIds) {
		AyuArchiveMedia::cancelForRecord(recordId);
	}
	NotifyChanges();
}

void clearDialogArchive(ID userId, ID dialogId) {
	AyuArchiveMedia::cancelForDialog(userId, dialogId);
	{
		std::lock_guard lock(gArchiveMutex);
		BumpDialogGenerationLocked(userId, dialogId);
		{
			std::lock_guard pendingLock(gPendingMutex);
			std::erase_if(gPendingSnapshots, [&](const CachedSnapshot &s) {
				return (s.userId == userId) && (s.dialogId == dialogId);
			});
		}
		RemoveDialogFromDeletedCache(userId, dialogId);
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
			Statement delCached(
				db,
				"DELETE FROM cached_messages "
				"WHERE user_id = ?1 AND dialog_id = ?2;");
			if (delCached.valid()) {
				sqlite3_bind_int64(delCached.get(), 1, userId);
				sqlite3_bind_int64(delCached.get(), 2, dialogId);
				sqlite3_step(delCached.get());
			}
			PruneEmptyPeerLocked(db, userId, dialogId);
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
	AyuArchiveMedia::cancelForDialog(userId, dialogId);
	NotifyChanges();
}

void clearAll() {
	gGeneration.fetch_add(1);
	gSyntheticIdEpoch.fetch_add(1);
	AyuArchiveMedia::cancelAll();
	{
		std::lock_guard lock(gArchiveMutex);
		gDialogGenerations.clear();
		{
			std::lock_guard pendingLock(gPendingMutex);
			gPendingSnapshots.clear();
		}
		ClearDeletedDialogsCache();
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
