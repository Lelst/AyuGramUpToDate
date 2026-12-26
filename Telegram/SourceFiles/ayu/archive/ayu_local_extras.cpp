// This file is a custom addition to AyuGramUpToDate (AyuGram Desktop fork).
//
// Licensed under the GNU General Public License v3.0 (same as the project).
// Written with the assistance of an LLM.
//
// Copyright @Lelst, 2026
#include "ayu/archive/ayu_local_extras.h"

#include "ayu/archive/ayu_archive.h"
#include "ayu/ayu_settings.h"
#include "ayu/libs/sqlite/sqlite3.h"
#include "ayu/utils/telegram_helpers.h"
#include "base/unixtime.h"
#include "data/data_channel.h"
#include "data/data_chat.h"
#include "data/data_document.h"
#include "data/data_forum.h"
#include "data/data_forum_topic.h"
#include "data/data_media_types.h"
#include "data/data_peer.h"
#include "data/data_session.h"
#include "data/data_user.h"
#include "data/data_web_page.h"
#include "history/history.h"
#include "history/history_item.h"
#include "lang/lang_keys.h"
#include "main/main_session.h"
#include "ui/boxes/confirm_box.h"
#include "ui/layers/generic_box.h"
#include "ui/widgets/buttons.h"
#include "ui/widgets/fields/input_field.h"
#include "ui/widgets/labels.h"
#include "ui/wrap/padding_wrap.h"
#include "ui/wrap/vertical_layout.h"
#include "window/window_session_controller.h"

#include "styles/style_ayu_styles.h"
#include "styles/style_boxes.h"
#include "styles/style_layers.h"
#include "styles/style_menu_icons.h"
#include "styles/style_settings.h"
#include "styles/style_widgets.h"

#include <crl/crl_on_main.h>
#include <rpl/combine.h>
#include <rpl/distinct_until_changed.h>
#include <rpl/filter.h>
#include <QtCore/QCoreApplication>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QLocale>
#include <QtCore/QUrl>
#include <QtGui/QPainter>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <mutex>
#include <string>

namespace AyuLocalExtras {
namespace {

constexpr auto kMaxNoteLength = 2000;
constexpr auto kMaxBookmarkPreviewLength = 180;

std::mutex gExtrasMutex;
sqlite3 *gExtrasDb = nullptr;
QString gOpenedExtrasPath;
bool gExtrasQuitConnected = false;
std::atomic<bool> gExtrasShuttingDown = false;

struct NoteChange {
	ID userId = 0;
	ID dialogId = 0;
};

rpl::event_stream<NoteChange> &NoteChangesStream() {
	static auto stream = rpl::event_stream<NoteChange>();
	return stream;
}

rpl::event_stream<> &BookmarkChangesStream() {
	static auto stream = rpl::event_stream<>();
	return stream;
}

void NotifyNoteChanges(ID userId, ID dialogId) {
	if (gExtrasShuttingDown.load()) {
		return;
	}
	crl::on_main([=] {
		NoteChangesStream().fire({ userId, dialogId });
	});
}

void NotifyBookmarkChanges() {
	if (gExtrasShuttingDown.load()) {
		return;
	}
	crl::on_main([] {
		BookmarkChangesStream().fire({});
	});
}

[[nodiscard]] bool ExecSql(sqlite3 *db, const char *sql) {
	char *error = nullptr;
	const auto rc = sqlite3_exec(db, sql, nullptr, nullptr, &error);
	if (rc != SQLITE_OK) {
		LOG(("AyuLocalExtras: SQL error: %1")
			.arg(error ? QString::fromUtf8(error) : u"unknown"_q));
		sqlite3_free(error);
		return false;
	}
	return true;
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
	if (db && sqlite3_prepare_v2(db, sql, -1, &_stmt, nullptr) != SQLITE_OK) {
		LOG(("AyuLocalExtras: Failed to prepare SQL: %1")
			.arg(QString::fromUtf8(sqlite3_errmsg(db))));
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
: _db(db)
, _active(db && ExecSql(db, "BEGIN IMMEDIATE;")) {
}

Transaction::~Transaction() {
	if (_active && !_committed && _db && !sqlite3_get_autocommit(_db)) {
		if (!ExecSql(_db, "ROLLBACK;")) {
			LOG(("AyuLocalExtras: Failed to roll back transaction"));
		}
	}
}

bool Transaction::active() const {
	return _active;
}

bool Transaction::commit() {
	if (!_active || _committed || !_db) {
		return false;
	}
	if (!ExecSql(_db, "COMMIT;")) {
		return false;
	}
	_committed = true;
	return true;
}

void BindQString(sqlite3_stmt *stmt, int index, const QString &value) {
	const auto utf8 = value.toUtf8();
	sqlite3_bind_text(
		stmt,
		index,
		utf8.constData(),
		int(utf8.size()),
		SQLITE_TRANSIENT);
}

[[nodiscard]] QString ReadQString(sqlite3_stmt *stmt, int col) {
	const auto data = sqlite3_column_text(stmt, col);
	const auto size = sqlite3_column_bytes(stmt, col);
	if (!data || size <= 0) {
		return {};
	}
	return QString::fromUtf8(reinterpret_cast<const char*>(data), size);
}

[[nodiscard]] QString DatabasePath() {
	return AyuArchive::rootPath() + u"/local_extras.db"_q;
}

void ExecPragma(sqlite3 *db, const char *sql) {
	if (!ExecSql(db, sql)) {
		LOG(("AyuLocalExtras: Pragma failed: %1").arg(QString::fromLatin1(sql)));
	}
}

void CloseLocked(bool checkpoint) {
	if (!gExtrasDb) {
		gOpenedExtrasPath.clear();
		return;
	}
	if (checkpoint) {
		sqlite3_wal_checkpoint_v2(
			gExtrasDb,
			nullptr,
			SQLITE_CHECKPOINT_TRUNCATE,
			nullptr,
			nullptr);
	}
	sqlite3_close(gExtrasDb);
	gExtrasDb = nullptr;
	gOpenedExtrasPath.clear();
}

sqlite3 *EnsureDatabaseLocked(bool createIfMissing) {
	if (gExtrasShuttingDown.load()) {
		return nullptr;
	}
	const auto dbPath = DatabasePath();
	if (gExtrasDb) {
		if (gOpenedExtrasPath != dbPath || !QFile::exists(dbPath)) {
			CloseLocked(false);
		} else {
			return gExtrasDb;
		}
	}
	if (!createIfMissing && !QFile::exists(dbPath)) {
		return nullptr;
	}
	if (createIfMissing) {
		QDir().mkpath(AyuArchive::rootPath());
	}
	const auto encoded = QFile::encodeName(dbPath);
	const auto flags = SQLITE_OPEN_READWRITE
		| (createIfMissing ? SQLITE_OPEN_CREATE : 0)
		| SQLITE_OPEN_FULLMUTEX;
	if (sqlite3_open_v2(encoded.constData(), &gExtrasDb, flags, nullptr)
			!= SQLITE_OK) {
		if (gExtrasDb) {
			sqlite3_close(gExtrasDb);
			gExtrasDb = nullptr;
		}
		gOpenedExtrasPath.clear();
		return nullptr;
	}
	gOpenedExtrasPath = dbPath;
	ExecPragma(gExtrasDb, "PRAGMA busy_timeout=5000;");
	ExecPragma(gExtrasDb, "PRAGMA journal_mode=WAL;");
	ExecPragma(gExtrasDb, "PRAGMA synchronous=NORMAL;");
	const char *schemaSql = R"SQL(
		CREATE TABLE IF NOT EXISTS peer_notes (
			user_id INTEGER NOT NULL,
			dialog_id INTEGER NOT NULL,
			note TEXT NOT NULL,
			updated_at INTEGER NOT NULL,
			PRIMARY KEY (user_id, dialog_id)
		);
		CREATE TABLE IF NOT EXISTS local_bookmarks (
			id INTEGER PRIMARY KEY AUTOINCREMENT,
			user_id INTEGER NOT NULL,
			dialog_id INTEGER NOT NULL,
			peer_type INTEGER NOT NULL,
			peer_title TEXT NOT NULL,
			topic_id INTEGER NOT NULL,
			message_id INTEGER NOT NULL,
			msg_date INTEGER NOT NULL,
			preview TEXT NOT NULL,
			created_at INTEGER NOT NULL,
			UNIQUE (user_id, dialog_id, message_id)
		);
		CREATE INDEX IF NOT EXISTS idx_bookmarks_user_time
			ON local_bookmarks (user_id, created_at DESC);
		CREATE TABLE IF NOT EXISTS faved_sticker_origins (
			user_id INTEGER NOT NULL,
			document_id INTEGER NOT NULL,
			set_id INTEGER NOT NULL,
			set_access_hash INTEGER NOT NULL,
			on_server INTEGER NOT NULL DEFAULT 0,
			PRIMARY KEY (user_id, document_id)
		);
	)SQL";
	if (!ExecSql(gExtrasDb, schemaSql)) {
		CloseLocked(false);
		return nullptr;
	}
	return gExtrasDb;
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

[[nodiscard]] PeerData *ResolvePeer(
		not_null<Main::Session*> session,
		ID dialogId,
		int peerType) {
	const auto bare = uint64(std::abs(dialogId));
	if (peerType == 0) {
		return session->data().userLoaded(UserId(bare));
	} else if (peerType == 1) {
		const auto chat = session->data().chatLoaded(ChatId(bare));
		return chat ? chat->migrateToOrMe().get() : nullptr;
	} else if (peerType == 2 || peerType == 3) {
		return session->data().channelLoaded(ChannelId(bare));
	}
	if (dialogId >= 0) {
		return session->data().userLoaded(UserId(bare));
	}
	if (const auto channel = session->data().channelLoaded(ChannelId(bare))) {
		return channel;
	}
	const auto chat = session->data().chatLoaded(ChatId(bare));
	return chat ? chat->migrateToOrMe().get() : nullptr;
}

[[nodiscard]] QString BookmarkPreview(not_null<HistoryItem*> item) {
	auto text = item->originalText().text.simplified();
	if (text.isEmpty()) {
		if (const auto media = item->media()) {
			if (media->photo()) {
				text = tr::ayu_ArchiveMediaFallbackPhoto(tr::now);
			} else if (const auto doc = media->document()) {
				text = doc->isVoiceMessage()
					? tr::ayu_ArchiveMediaFallbackVoice(tr::now)
					: doc->isVideoMessage()
					? tr::ayu_ArchiveMediaFallbackVideoNote(tr::now)
					: doc->isAnimation()
					? tr::ayu_ArchiveMediaFallbackAnimation(tr::now)
					: doc->isVideoFile()
					? tr::ayu_ArchiveMediaFallbackVideo(tr::now)
					: doc->sticker()
					? tr::ayu_ArchiveMediaFallbackSticker(tr::now)
					: doc->isAudioFile()
					? tr::ayu_ArchiveMediaFallbackAudio(tr::now)
					: tr::ayu_ArchiveMediaFallbackDocument(tr::now);
			} else if (const auto webpage = media->webpage()) {
				text = !webpage->title.isEmpty()
					? webpage->title.simplified()
					: !webpage->siteName.isEmpty()
					? webpage->siteName.simplified()
					: !webpage->displayUrl.isEmpty()
					? webpage->displayUrl.simplified()
					: webpage->url.simplified();
			} else {
				text = media->notificationText().text.simplified();
			}
		}
	}
	if (text.size() > kMaxBookmarkPreviewLength) {
		text = text.left(kMaxBookmarkPreviewLength - 1) + u"…"_q;
	}
	return text;
}

[[nodiscard]] QString EscapeLike(const QString &query) {
	auto escaped = QString();
	escaped.reserve(query.size() + 2);
	escaped.append(u'%');
	for (const auto ch : query) {
		if (ch == u'%' || ch == u'_' || ch == u'\\') {
			escaped.append(u'\\');
		}
		escaped.append(ch);
	}
	escaped.append(u'%');
	return escaped;
}

[[nodiscard]] bool IsTelegramHost(const QString &host) {
	return host == u"t.me"_q
		|| host.endsWith(u".t.me"_q)
		|| host == u"telegram.me"_q
		|| host.endsWith(u".telegram.me"_q)
		|| host == u"telegram.dog"_q
		|| host.endsWith(u".telegram.dog"_q);
}

[[nodiscard]] bool IsYouTubeOrSpotifyHost(const QString &host) {
	return host == u"youtu.be"_q
		|| host == u"youtube.com"_q
		|| host.endsWith(u".youtube.com"_q)
		|| host == u"spotify.com"_q
		|| host.endsWith(u".spotify.com"_q);
}

[[nodiscard]] bool IsTwitterHost(const QString &host) {
	return host == u"x.com"_q
		|| host.endsWith(u".x.com"_q)
		|| host == u"twitter.com"_q
		|| host.endsWith(u".twitter.com"_q);
}

[[nodiscard]] bool IsTrackingQueryKey(
		const QString &host,
		const QString &rawKey) {
	const auto key = rawKey.toLower();
	if (key.startsWith(u"utm_"_q)) {
		return true;
	}
	static const auto kExactKeys = std::array{
		u"fbclid"_q,
		u"gclid"_q,
		u"gbraid"_q,
		u"wbraid"_q,
		u"dclid"_q,
		u"msclkid"_q,
		u"yclid"_q,
		u"ttclid"_q,
		u"twclid"_q,
		u"li_fat_id"_q,
		u"mc_cid"_q,
		u"mc_eid"_q,
		u"igshid"_q,
		u"igsh"_q,
		u"ref_src"_q,
		u"ref_url"_q,
		u"spm"_q,
		u"_hsenc"_q,
		u"_hsmi"_q,
		u"mkt_tok"_q,
		u"vero_id"_q,
		u"oly_enc_id"_q,
		u"oly_anon_id"_q,
		u"rdid"_q,
		u"sc_channel"_q,
		u"sc_campaign"_q,
		u"sc_medium"_q,
		u"sc_source"_q,
		u"sc_content"_q,
	};
	for (const auto &tracker : kExactKeys) {
		if (key == tracker) {
			return true;
		}
	}
	if (IsYouTubeOrSpotifyHost(host)
		&& (key == u"si"_q || key == u"feature"_q || key == u"pp"_q)) {
		return true;
	}
	if (IsTwitterHost(host) && key == u"s"_q) {
		return true;
	}
	return false;
}

} // namespace

void initialize() {
	std::lock_guard lock(gExtrasMutex);
	if (!gExtrasQuitConnected) {
		if (const auto app = QCoreApplication::instance()) {
			QObject::connect(app, &QCoreApplication::aboutToQuit, [] {
				shutdown();
			});
			gExtrasQuitConnected = true;
		}
	}
}

void shutdown() {
	std::lock_guard lock(gExtrasMutex);
	gExtrasShuttingDown.store(true);
	CloseLocked(true);
}

QString getPeerNote(ID userId, ID dialogId) {
	std::lock_guard lock(gExtrasMutex);
	const auto db = EnsureDatabaseLocked(false);
	if (!db) {
		return {};
	}
	Statement stmt(
		db,
		"SELECT note FROM peer_notes WHERE user_id = ?1 AND dialog_id = ?2 LIMIT 1;");
	if (!stmt.valid()) {
		return {};
	}
	sqlite3_bind_int64(stmt.get(), 1, userId);
	sqlite3_bind_int64(stmt.get(), 2, dialogId);
	if (sqlite3_step(stmt.get()) == SQLITE_ROW) {
		return ReadQString(stmt.get(), 0);
	}
	return {};
}

bool setPeerNote(ID userId, ID dialogId, const QString &note) {
	const auto trimmed = note.trimmed();
	auto ok = false;
	{
		std::lock_guard lock(gExtrasMutex);
		if (gExtrasShuttingDown.load()) {
			return false;
		}
		if (trimmed.isEmpty() && !gExtrasDb && !QFile::exists(DatabasePath())) {
			return true;
		}
		const auto db = EnsureDatabaseLocked(!trimmed.isEmpty());
		if (!db) {
			return false;
		}
		if (trimmed.isEmpty()) {
			Statement del(
				db,
				"DELETE FROM peer_notes WHERE user_id = ?1 AND dialog_id = ?2;");
			if (del.valid()) {
				sqlite3_bind_int64(del.get(), 1, userId);
				sqlite3_bind_int64(del.get(), 2, dialogId);
				ok = (sqlite3_step(del.get()) == SQLITE_DONE);
			}
		} else {
			Statement upsert(
				db,
				"INSERT INTO peer_notes (user_id, dialog_id, note, updated_at) "
				"VALUES (?1, ?2, ?3, ?4) "
				"ON CONFLICT(user_id, dialog_id) DO UPDATE SET "
				"note = excluded.note, updated_at = excluded.updated_at;");
			if (upsert.valid()) {
				sqlite3_bind_int64(upsert.get(), 1, userId);
				sqlite3_bind_int64(upsert.get(), 2, dialogId);
				BindQString(upsert.get(), 3, trimmed);
				sqlite3_bind_int64(upsert.get(), 4, base::unixtime::now());
				ok = (sqlite3_step(upsert.get()) == SQLITE_DONE);
			}
		}
	}
	if (ok) {
		NotifyNoteChanges(userId, dialogId);
	}
	return ok;
}

rpl::producer<TextWithEntities> PeerNoteValue(not_null<PeerData*> peer) {
	const auto userId = SessionUserId(&peer->session());
	const auto dialogId = getDialogIdFromPeer(peer);
	return rpl::combine(
		AyuSettings::getInstance().enableLocalNotesValue(),
		rpl::single(rpl::empty) | rpl::then(
			NoteChangesStream().events()
			| rpl::filter([=](NoteChange change) {
				return (change.userId == userId)
					&& (change.dialogId == dialogId);
			})
			| rpl::to_empty)
	) | rpl::map([=](bool enabled, rpl::empty_value) {
		if (!enabled) {
			return tr::marked();
		}
		const auto note = getPeerNote(userId, dialogId);
		return note.isEmpty() ? tr::marked() : tr::marked(note);
	}) | rpl::distinct_until_changed();
}

void ShowPeerNoteBox(
		not_null<Window::SessionController*> controller,
		not_null<PeerData*> peer) {
	const auto userId = SessionUserId(&peer->session());
	const auto dialogId = getDialogIdFromPeer(peer);
	const auto existing = getPeerNote(userId, dialogId);
	const auto peerName = peer->name();

	controller->show(Box([=](not_null<Ui::GenericBox*> box) {
		box->setTitle(tr::ayu_LocalNoteTitle());
		box->addRow(object_ptr<Ui::FlatLabel>(
			box,
			peerName,
			st::boxLabel));
		const auto field = box->addRow(
			object_ptr<Ui::InputField>(
				box,
				st::defaultInputField,
				Ui::InputField::Mode::MultiLine,
				tr::ayu_LocalNotePlaceholder(),
				existing),
			st::boxRowPadding);
		field->setMaxLength(kMaxNoteLength);
		box->setFocusCallback([=] {
			field->setFocusFast();
		});

		const auto save = [=] {
			const auto trimmed = field->getLastText().trimmed();
			if (trimmed.isEmpty() && existing.isEmpty()) {
				box->closeBox();
				return;
			}
			const auto ok = setPeerNote(userId, dialogId, trimmed);
			box->closeBox();
			if (ok) {
				controller->showToast(trimmed.isEmpty()
					? tr::ayu_LocalNoteDeletedToast(tr::now)
					: tr::ayu_LocalNoteSavedToast(tr::now));
			}
		};
		field->submits() | rpl::on_next(save, field->lifetime());

		if (!existing.isEmpty()) {
			box->addLeftButton(tr::lng_box_delete(), [=] {
				const auto ok = setPeerNote(userId, dialogId, QString());
				box->closeBox();
				if (ok) {
					controller->showToast(tr::ayu_LocalNoteDeletedToast(tr::now));
				}
			}, st::attentionBoxButton);
		}
		box->addButton(tr::lng_settings_save(), save);
		box->addButton(tr::lng_cancel(), [=] {
			box->closeBox();
		});
	}));
}

bool isBookmarked(not_null<HistoryItem*> item) {
	const auto userId = SessionUserId(&item->history()->session());
	const auto dialogId = getDialogIdFromPeer(item->history()->peer);
	std::lock_guard lock(gExtrasMutex);
	const auto db = EnsureDatabaseLocked(false);
	if (!db) {
		return false;
	}
	Statement stmt(
		db,
		"SELECT 1 FROM local_bookmarks "
		"WHERE user_id = ?1 AND dialog_id = ?2 AND message_id = ?3 LIMIT 1;");
	if (!stmt.valid()) {
		return false;
	}
	sqlite3_bind_int64(stmt.get(), 1, userId);
	sqlite3_bind_int64(stmt.get(), 2, dialogId);
	sqlite3_bind_int(stmt.get(), 3, item->id.bare);
	return (sqlite3_step(stmt.get()) == SQLITE_ROW);
}

std::optional<bool> toggleBookmark(not_null<HistoryItem*> item) {
	const auto peer = item->history()->peer;
	const auto userId = SessionUserId(&item->history()->session());
	const auto dialogId = getDialogIdFromPeer(peer);
	const auto messageId = item->id.bare;
	const auto topicId = item->history()->isForum()
		? item->topicRootId().bare
		: ID(0);
	const auto preview = BookmarkPreview(item);
	auto result = std::optional<bool>();

	{
		std::lock_guard lock(gExtrasMutex);
		const auto db = EnsureDatabaseLocked(true);
		if (!db) {
			return std::nullopt;
		}
		Statement find(
			db,
			"SELECT id FROM local_bookmarks "
			"WHERE user_id = ?1 AND dialog_id = ?2 AND message_id = ?3 LIMIT 1;");
		if (!find.valid()) {
			return std::nullopt;
		}
		sqlite3_bind_int64(find.get(), 1, userId);
		sqlite3_bind_int64(find.get(), 2, dialogId);
		sqlite3_bind_int(find.get(), 3, messageId);
		auto existingId = ID(0);
		const auto rc = sqlite3_step(find.get());
		if (rc == SQLITE_ROW) {
			existingId = sqlite3_column_int64(find.get(), 0);
		} else if (rc != SQLITE_DONE) {
			return std::nullopt;
		}
		if (existingId > 0) {
			Statement del(db, "DELETE FROM local_bookmarks WHERE id = ?1;");
			if (del.valid()) {
				sqlite3_bind_int64(del.get(), 1, existingId);
				if (sqlite3_step(del.get()) == SQLITE_DONE) {
					result = false;
				}
			}
		} else {
			Statement ins(
				db,
				"INSERT OR REPLACE INTO local_bookmarks ("
				"user_id, dialog_id, peer_type, peer_title, topic_id, "
				"message_id, msg_date, preview, created_at"
				") VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9);");
			if (ins.valid()) {
				sqlite3_bind_int64(ins.get(), 1, userId);
				sqlite3_bind_int64(ins.get(), 2, dialogId);
				sqlite3_bind_int(ins.get(), 3, PeerTypeForPeer(peer));
				BindQString(ins.get(), 4, peer->name());
				sqlite3_bind_int64(ins.get(), 5, topicId);
				sqlite3_bind_int(ins.get(), 6, messageId);
				sqlite3_bind_int(ins.get(), 7, item->date());
				BindQString(ins.get(), 8, preview);
				sqlite3_bind_int64(ins.get(), 9, base::unixtime::now());
				if (sqlite3_step(ins.get()) == SQLITE_DONE) {
					result = true;
				}
			}
		}
	}

	if (result.has_value()) {
		NotifyBookmarkChanges();
	}
	return result;
}

std::vector<BookmarkEntry> getBookmarks(
		ID userId,
		const QString &searchQuery) {
	std::lock_guard lock(gExtrasMutex);
	const auto db = EnsureDatabaseLocked(false);
	if (!db) {
		return {};
	}
	const auto trimmed = searchQuery.trimmed();
	const auto hasQuery = !trimmed.isEmpty();
	const auto sql = hasQuery
		? "SELECT id, user_id, dialog_id, peer_type, peer_title, topic_id, "
		  "message_id, msg_date, preview, created_at FROM local_bookmarks "
		  "WHERE user_id = ?1 "
		  "AND (peer_title LIKE ?2 ESCAPE '\\' OR preview LIKE ?2 ESCAPE '\\') "
		  "ORDER BY created_at DESC;"
		: "SELECT id, user_id, dialog_id, peer_type, peer_title, topic_id, "
		  "message_id, msg_date, preview, created_at FROM local_bookmarks "
		  "WHERE user_id = ?1 ORDER BY created_at DESC;";
	Statement stmt(db, sql);
	if (!stmt.valid()) {
		return {};
	}
	sqlite3_bind_int64(stmt.get(), 1, userId);
	if (hasQuery) {
		BindQString(stmt.get(), 2, EscapeLike(trimmed));
	}
	auto result = std::vector<BookmarkEntry>();
	while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
		auto entry = BookmarkEntry();
		entry.id = sqlite3_column_int64(stmt.get(), 0);
		entry.userId = sqlite3_column_int64(stmt.get(), 1);
		entry.dialogId = sqlite3_column_int64(stmt.get(), 2);
		entry.peerType = sqlite3_column_int(stmt.get(), 3);
		entry.peerTitle = ReadQString(stmt.get(), 4);
		entry.topicId = sqlite3_column_int64(stmt.get(), 5);
		entry.messageId = sqlite3_column_int(stmt.get(), 6);
		entry.msgDate = sqlite3_column_int(stmt.get(), 7);
		entry.preview = ReadQString(stmt.get(), 8);
		entry.createdAt = sqlite3_column_int(stmt.get(), 9);
		result.push_back(std::move(entry));
	}
	return result;
}

void removeBookmark(ID bookmarkId) {
	{
		std::lock_guard lock(gExtrasMutex);
		const auto db = EnsureDatabaseLocked(false);
		if (!db) {
			return;
		}
		Statement del(db, "DELETE FROM local_bookmarks WHERE id = ?1;");
		if (del.valid()) {
			sqlite3_bind_int64(del.get(), 1, bookmarkId);
			sqlite3_step(del.get());
		}
	}
	NotifyBookmarkChanges();
}

void clearBookmarks(ID userId) {
	{
		std::lock_guard lock(gExtrasMutex);
		const auto db = EnsureDatabaseLocked(false);
		if (!db) {
			return;
		}
		Statement del(db, "DELETE FROM local_bookmarks WHERE user_id = ?1;");
		if (del.valid()) {
			sqlite3_bind_int64(del.get(), 1, userId);
			sqlite3_step(del.get());
		}
	}
	NotifyBookmarkChanges();
}

void ShowBookmarksBox(not_null<Window::SessionController*> controller) {
	const auto userId = SessionUserId(&controller->session());
	controller->show(Box([=](not_null<Ui::GenericBox*> box) {
		box->setTitle(tr::ayu_LocalBookmarksTitle());
		box->setWidth(st::boxWideWidth);

		const auto search = box->setPinnedToTopContent(
			object_ptr<Ui::PaddingWrap<Ui::InputField>>(
				box,
				object_ptr<Ui::InputField>(
					box,
					st::defaultMultiSelectSearchField,
					tr::lng_dlg_filter()),
				st::boxRowPadding));
		const auto list = box->addRow(
			object_ptr<Ui::VerticalLayout>(box),
			QMargins());

		const auto populate = [=](const QString &query) {
			list->clear();
			const auto entries = getBookmarks(userId, query);
			if (entries.empty()) {
				list->add(
					object_ptr<Ui::PaddingWrap<Ui::FlatLabel>>(
						list,
						object_ptr<Ui::FlatLabel>(
							list,
							query.trimmed().isEmpty()
								? tr::ayu_LocalBookmarksEmpty()
								: tr::lng_inline_bot_no_results(),
							st::boxLabel),
						st::boxRowPadding));
				list->resizeToWidth(
					list->width() > 0 ? list->width() : st::boxWideWidth);
				return;
			}
			const auto locale = QLocale();
			for (const auto &entry : entries) {
				const auto rowWrap = list->add(
					object_ptr<Ui::RippleButton>(
						list,
						st::defaultRippleAnimationBgOver));
				rowWrap->paintRequest(
				) | rpl::on_next([=](QRect clip) {
					auto p = QPainter(rowWrap);
					if (rowWrap->isOver() || rowWrap->isDown()) {
						p.fillRect(clip, st::windowBgOver);
					}
					rowWrap->paintRipple(p, 0, 0);
				}, rowWrap->lifetime());
				const auto inner = Ui::CreateChild<Ui::VerticalLayout>(rowWrap);
				const auto peerTitle = entry.peerTitle.isEmpty()
					? u"ID: %1"_q.arg(std::abs(entry.dialogId))
					: entry.peerTitle;
				const auto dateText = entry.msgDate > 0
					? locale.toString(
						base::unixtime::parse(entry.msgDate),
						QLocale::ShortFormat)
					: QString();
				const auto header = dateText.isEmpty()
					? peerTitle
					: (peerTitle + u" · "_q + dateText);
				inner->add(object_ptr<Ui::FlatLabel>(
					inner,
					rpl::single(tr::bold(header)),
					st::defaultFlatLabel));
				inner->add(object_ptr<Ui::FlatLabel>(
					inner,
					entry.preview,
					st::boxLabel));
				inner->setAttribute(Qt::WA_TransparentForMouseEvents);

				const auto removeBtn = Ui::CreateChild<Ui::IconButton>(
					rowWrap,
					st::ayuBookmarkRemoveButton);
				removeBtn->setClickedCallback([id = entry.id] {
					removeBookmark(id);
				});

				const auto dialogId = entry.dialogId;
				const auto peerType = entry.peerType;
				const auto topicId = MsgId(entry.topicId);
				const auto messageId = MsgId(entry.messageId);
				rowWrap->setClickedCallback([=] {
					if (const auto peer = ResolvePeer(
							&controller->session(),
							dialogId,
							peerType)) {
						box->closeBox();
						if (topicId > 0) {
							if (const auto forum = peer->forum()) {
								if (const auto topic = forum->topicFor(topicId)) {
									controller->showTopic(
										topic,
										messageId,
										Window::SectionShow::Way::Forward);
									return;
								}
								forum->requestTopic(
									topicId,
									crl::guard(controller, [=] {
										const auto f = peer->forum();
										if (const auto loaded = f
											? f->topicFor(topicId)
											: nullptr) {
											controller->showTopic(
												loaded,
												messageId,
												Window::SectionShow::Way::Forward);
										} else {
											controller->showPeerHistory(
												peer,
												Window::SectionShow::Way::Forward,
												messageId);
										}
									}));
								return;
							}
						}
						controller->showPeerHistory(
							peer,
							Window::SectionShow::Way::Forward,
							messageId);
					} else {
						controller->showToast(
							tr::ayu_LocalBookmarkPeerUnavailable(tr::now));
					}
				});
				rowWrap->widthValue(
				) | rpl::on_next([=](int width) {
					const auto pad = st::boxRowPadding.left();
					const auto btnSize = removeBtn->size();
					const auto textW = std::max(
						0,
						width - pad * 2 - btnSize.width() - st::normalFont->spacew * 2);
					inner->resizeToWidth(textW);
					const auto h = std::max(
						inner->height() + st::boxLittleSkip * 2,
						btnSize.height() + st::boxLittleSkip * 2);
					inner->moveToLeft(pad, (h - inner->height()) / 2);
					rowWrap->resize(width, h);
					removeBtn->moveToRight(
						pad,
						(h - btnSize.height()) / 2);
				}, rowWrap->lifetime());
			}
			list->resizeToWidth(
				list->width() > 0 ? list->width() : st::boxWideWidth);
		};

		search->entity()->changes(
		) | rpl::on_next([=] {
			populate(search->entity()->getLastText());
		}, box->lifetime());

		BookmarkChangesStream().events(
		) | rpl::on_next([=] {
			populate(search->entity()->getLastText());
		}, box->lifetime());

		populate(QString());

		box->addLeftButton(tr::ayu_LocalBookmarksClearAll(), [=] {
			if (getBookmarks(userId).empty()) {
				return;
			}
			controller->show(Ui::MakeConfirmBox({
				.text = tr::ayu_LocalBookmarksClearConfirmText(),
				.confirmed = [=](Fn<void()> &&close) {
					clearBookmarks(userId);
					close();
				},
				.confirmText = tr::ayu_ArchiveDeleteAllConfirm(),
				.cancelText = tr::lng_cancel(),
				.confirmStyle = &st::attentionBoxButton,
			}));
		}, st::attentionBoxButton);
		box->addButton(tr::lng_close(), [=] {
			box->closeBox();
		});
		box->setFocusCallback([=] {
			search->entity()->setFocusFast();
		});
	}));
}

std::vector<FavedStickerOrigin> getFavedStickerOrigins(ID userId) {
	std::lock_guard lock(gExtrasMutex);
	const auto db = EnsureDatabaseLocked(false);
	if (!db) {
		return {};
	}
	Statement stmt(
		db,
		"SELECT document_id, set_id, set_access_hash, on_server "
		"FROM faved_sticker_origins WHERE user_id = ?1;");
	if (!stmt.valid()) {
		return {};
	}
	sqlite3_bind_int64(stmt.get(), 1, userId);
	auto result = std::vector<FavedStickerOrigin>();
	while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
		result.push_back({
			.documentId = static_cast<uint64>(
				sqlite3_column_int64(stmt.get(), 0)),
			.setId = static_cast<uint64>(
				sqlite3_column_int64(stmt.get(), 1)),
			.setAccessHash = static_cast<uint64>(
				sqlite3_column_int64(stmt.get(), 2)),
			.onServer = (sqlite3_column_int(stmt.get(), 3) != 0),
		});
	}
	return result;
}

void syncFavedStickerOrigins(
		ID userId,
		const std::vector<FavedStickerOrigin> &origins) {
	std::lock_guard lock(gExtrasMutex);
	const auto db = EnsureDatabaseLocked(!origins.empty());
	if (!db) {
		return;
	}
	Transaction tx(db);
	if (!tx.active()) {
		return;
	}
	if (origins.empty()) {
		{
			Statement del(
				db,
				"DELETE FROM faved_sticker_origins WHERE user_id = ?1;");
			if (!del.valid()) {
				return;
			}
			sqlite3_bind_int64(del.get(), 1, userId);
			if (sqlite3_step(del.get()) != SQLITE_DONE) {
				return;
			}
		}
		if (!tx.commit()) {
			LOG(("AyuLocalExtras: Failed to commit faved sticker clear"));
		}
		return;
	}
	{
		Statement upsert(
			db,
			"INSERT INTO faved_sticker_origins ("
			"user_id, document_id, set_id, set_access_hash, on_server"
			") VALUES (?1, ?2, ?3, ?4, ?5) "
			"ON CONFLICT(user_id, document_id) DO UPDATE SET "
			"set_id = CASE WHEN excluded.set_id != 0 "
			"THEN excluded.set_id ELSE faved_sticker_origins.set_id END, "
			"set_access_hash = CASE WHEN excluded.set_id != 0 "
			"THEN excluded.set_access_hash "
			"ELSE faved_sticker_origins.set_access_hash END, "
			"on_server = excluded.on_server;");
		if (!upsert.valid()) {
			return;
		}
		for (const auto &entry : origins) {
			sqlite3_reset(upsert.get());
			sqlite3_clear_bindings(upsert.get());
			sqlite3_bind_int64(upsert.get(), 1, userId);
			sqlite3_bind_int64(
				upsert.get(),
				2,
				static_cast<sqlite3_int64>(entry.documentId));
			sqlite3_bind_int64(
				upsert.get(),
				3,
				static_cast<sqlite3_int64>(entry.setId));
			sqlite3_bind_int64(
				upsert.get(),
				4,
				static_cast<sqlite3_int64>(entry.setAccessHash));
			sqlite3_bind_int(upsert.get(), 5, entry.onServer ? 1 : 0);
			if (sqlite3_step(upsert.get()) != SQLITE_DONE) {
				return;
			}
		}
		auto deleteSql = std::string(
			"DELETE FROM faved_sticker_origins "
			"WHERE user_id = ?1 AND document_id NOT IN (");
		for (auto i = 0; i != int(origins.size()); ++i) {
			if (i > 0) {
				deleteSql += ',';
			}
			deleteSql += '?';
			deleteSql += std::to_string(i + 2);
		}
		deleteSql += ");";
		Statement prune(db, deleteSql.c_str());
		if (!prune.valid()) {
			return;
		}
		sqlite3_bind_int64(prune.get(), 1, userId);
		for (auto i = 0; i != int(origins.size()); ++i) {
			sqlite3_bind_int64(
				prune.get(),
				i + 2,
				static_cast<sqlite3_int64>(origins[i].documentId));
		}
		if (sqlite3_step(prune.get()) != SQLITE_DONE) {
			return;
		}
	}
	if (!tx.commit()) {
		LOG(("AyuLocalExtras: Failed to commit faved sticker sync"));
	}
}

QString CleanTrackingUrl(const QString &url) {
	if (!AyuSettings::getInstance().stripUrlTrackingParams() || url.isEmpty()) {
		return url;
	}
	const auto parsed = QUrl(url);
	if (!parsed.isValid() || !parsed.hasQuery()) {
		return url;
	}
	const auto scheme = parsed.scheme().toLower();
	if (scheme != u"http"_q && scheme != u"https"_q) {
		return url;
	}
	auto host = parsed.host().toLower();
	while (host.endsWith('.')) {
		host.chop(1);
	}
	if (host.isEmpty() || IsTelegramHost(host)) {
		return url;
	}
	const auto rawQuery = parsed.query(QUrl::FullyEncoded);
	auto joined = QString();
	auto removedAny = false;
	auto first = true;
	for (const auto part : QStringView(rawQuery).split('&')) {
		const auto eq = part.indexOf('=');
		const auto rawKey = (eq >= 0) ? part.left(eq) : part;
		const auto key = QUrl::fromPercentEncoding(rawKey.toUtf8());
		if (IsTrackingQueryKey(host, key)) {
			removedAny = true;
			continue;
		}
		if (!first) {
			joined.append('&');
		}
		first = false;
		joined.append(part);
	}
	if (!removedAny) {
		return url;
	}
	auto result = parsed;
	result.setQuery(
		joined.isEmpty() ? QString() : joined,
		QUrl::StrictMode);
	if (!result.isValid()) {
		return url;
	}
	return QString::fromUtf8(result.toEncoded());
}

} // namespace AyuLocalExtras
