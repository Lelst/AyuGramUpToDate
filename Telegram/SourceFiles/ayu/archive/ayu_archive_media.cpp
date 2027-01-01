// This file is a custom addition to AyuGramUpToDate (AyuGram Desktop fork).
//
// Licensed under the GNU General Public License v3.0 (same as the project).
// Written with the assistance of an LLM.
//
// Copyright @Lelst, 2026
#include "ayu/archive/ayu_archive_media.h"

#include "ayu/archive/ayu_archive.h"
#include "ayu/ayu_settings.h"
#include "ayu/libs/json.hpp"
#include "ayu/utils/ayu_mapper.h"
#include "ayu/utils/telegram_helpers.h"
#include "api/api_text_entities.h"
#include "base/timer.h"
#include "base/unixtime.h"
#include "core/file_location.h"
#include "data/data_channel.h"
#include "data/data_chat.h"
#include "data/data_document.h"
#include "data/data_document_media.h"
#include "data/data_file_origin.h"
#include "data/data_forum_topic.h"
#include "data/data_media_types.h"
#include "data/data_messages.h"
#include "data/data_peer.h"
#include "data/data_photo.h"
#include "data/data_photo_media.h"
#include "data/data_session.h"
#include "data/data_streaming.h"
#include "data/data_types.h"
#include "data/data_user.h"
#include "history/history.h"
#include "history/history_item.h"
#include "history/history_item_components.h"
#include "lang/lang_keys.h"
#include "lang_auto.h"
#include "main/main_session.h"
#include "media/streaming/media_streaming_reader.h"
#include "storage/cache/storage_cache_database.h"
#include "storage/cache/storage_cache_types.h"
#include "storage/file_download.h"
#include "storage/file_download_mtproto.h"
#include "storage/streamed_file_downloader.h"
#include "ui/image/image.h"
#include "ui/image/image_location_factory.h"
#include "ui/image/image_prepare.h"
#include "ui/text/text_utilities.h"

#include <crl/crl_async.h>
#include <crl/crl_on_main.h>
#include <QtCore/QBuffer>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QMimeDatabase>
#include <QtCore/QTextBoundaryFinder>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <limits>
#include <map>
#include <memory>
#include <variant>

namespace AyuArchiveMedia {
namespace {

constexpr auto kMaxAutoCloudBytes = int64(50) * 1024 * 1024;
constexpr auto kPhotoWaitTimeout = crl::time(3) * 60 * 1000;
constexpr auto kDocWaitTimeout = crl::time(5) * 60 * 1000;
constexpr auto kMaxThumbSide = 320;
constexpr char kPartialPrefix[] = "partial:";
constexpr auto kPartialPrefixSize = int(sizeof(kPartialPrefix) - 1);

[[nodiscard]] bool IsPartialCacheData(const QByteArray &bytes) {
	return bytes.startsWith(kPartialPrefix);
}

[[nodiscard]] QByteArray StripPartialPrefix(const QByteArray &bytes) {
	return IsPartialCacheData(bytes) ? bytes.mid(kPartialPrefixSize) : bytes;
}

[[nodiscard]] bool IsValidImageBytes(const QByteArray &bytes) {
	if (bytes.isEmpty()) {
		return false;
	}
	return !Images::Read({ .content = bytes }).image.isNull();
}

[[nodiscard]] Data::PhotoSize BestPhotoSize(not_null<PhotoData*> photo) {
	for (const auto size : {
			Data::PhotoSize::Large,
			Data::PhotoSize::Thumbnail,
			Data::PhotoSize::Small }) {
		if (photo->location(size).valid()) {
			return size;
		}
	}
	return Data::PhotoSize::Large;
}

void WriteCacheKey(
		nlohmann::json &j,
		const char *highKey,
		const char *lowKey,
		const Storage::Cache::Key &key) {
	if (key.valid()) {
		j[highKey] = key.high;
		j[lowKey] = key.low;
	}
}

[[nodiscard]] Storage::Cache::Key ReadCacheKey(
		const nlohmann::json &j,
		const char *highKey,
		const char *lowKey) {
	return {
		.high = j.value(highKey, uint64(0)),
		.low = j.value(lowKey, uint64(0)),
	};
}

struct ActiveCapture {
	ID recordId = 0;
	ID userId = 0;
	ID dialogId = 0;
	uint64 generation = 0;
	uint64 token = 0;
	QString tempPath;
	QString finalRelPath;
	std::unique_ptr<FileLoader> loader;
	std::shared_ptr<Data::PhotoMedia> photoView;
	std::shared_ptr<Data::DocumentMedia> documentView;
	std::unique_ptr<base::Timer> timeout;
	rpl::lifetime lifetime;
};

std::map<ID, std::unique_ptr<ActiveCapture>> gActiveCaptures;
std::atomic<uint64> gNextCaptureToken{ 0 };
std::atomic<uint64> gTempFileCounter{ 0 };

[[nodiscard]] uint64 NextCaptureToken() {
	return ++gNextCaptureToken;
}

void RemoveTempFile(const QString &path) {
	if (!path.isEmpty() && QFile::exists(path)) {
		QFile::remove(path);
	}
}

void CleanupCapture(ID recordId, uint64 expectedToken = 0) {
	const auto it = gActiveCaptures.find(recordId);
	if (it == gActiveCaptures.end()) {
		return;
	}
	if (expectedToken != 0 && it->second->token != expectedToken) {
		return;
	}
	const auto entry = std::move(it->second);
	gActiveCaptures.erase(it);
	// WHY: FileLoader::cancel() fires _updates.fire_done() synchronously, so
	// drop subscriptions before cancelling to prevent stale done handlers.
	entry->lifetime.destroy();
	if (entry->timeout) {
		entry->timeout->cancel();
	}
	if (entry->loader) {
		entry->loader->cancel();
		entry->loader = nullptr;
	}
	RemoveTempFile(entry->tempPath);
}

[[nodiscard]] bool IsCaptureStillValid(
		ID recordId,
		uint64 generation,
		uint64 captureToken) {
	if (generation != AyuArchive::generation()) {
		return false;
	}
	const auto it = gActiveCaptures.find(recordId);
	return (it != gActiveCaptures.end())
		&& (it->second->generation == generation)
		&& (it->second->token == captureToken);
}

[[nodiscard]] QByteArray EncodeJpeg(const QImage &image, int quality = 90) {
	if (image.isNull()) {
		return {};
	}
	auto bytes = QByteArray();
	auto buffer = QBuffer(&bytes);
	buffer.open(QIODevice::WriteOnly);
	if (!image.save(&buffer, "JPG", quality)) {
		return {};
	}
	return bytes;
}

[[nodiscard]] QString SafeExtension(
		const QString &fileName,
		const QString &mimeType,
		AyuArchive::MediaKind kind) {
	auto ext = QFileInfo(fileName).suffix().toLower();
	if (ext.isEmpty() || ext.size() > 10) {
		const auto mime = QMimeDatabase().mimeTypeForName(mimeType);
		if (mime.isValid()) {
			ext = mime.preferredSuffix().toLower();
		}
	}
	if (ext.isEmpty()) {
		switch (kind) {
		case AyuArchive::MediaKind::Photo: ext = u"jpg"_q; break;
		case AyuArchive::MediaKind::Video:
		case AyuArchive::MediaKind::VideoNote:
		case AyuArchive::MediaKind::Animation: ext = u"mp4"_q; break;
		case AyuArchive::MediaKind::Voice: ext = u"ogg"_q; break;
		case AyuArchive::MediaKind::Sticker: ext = u"webp"_q; break;
		case AyuArchive::MediaKind::Audio: ext = u"mp3"_q; break;
		default: ext = u"bin"_q; break;
		}
	}
	auto cleaned = QString();
	for (const auto ch : ext) {
		if (ch.isLetterOrNumber()) {
			cleaned.append(ch);
		}
	}
	return cleaned.isEmpty() ? u"bin"_q : cleaned;
}

[[nodiscard]] QString WriteBytesAtomic(
		const QString &absTargetPath,
		const QByteArray &bytes) {
	if (bytes.isEmpty() || absTargetPath.isEmpty()) {
		return {};
	}
	const auto dir = QFileInfo(absTargetPath).absolutePath();
	if (!QDir().mkpath(dir)) {
		return {};
	}
	const auto tempPath = absTargetPath
		+ u".%1.part"_q.arg(++gTempFileCounter);
	QFile::remove(tempPath);
	auto file = QFile(tempPath);
	if (!file.open(QIODevice::WriteOnly)
		|| file.write(bytes) != bytes.size()
		|| !file.flush()) {
		file.close();
		QFile::remove(tempPath);
		return {};
	}
	file.close();
	QFile::remove(absTargetPath);
	if (!QFile::rename(tempPath, absTargetPath)) {
		QFile::remove(tempPath);
		return {};
	}
	return absTargetPath;
}

[[nodiscard]] QString CopyFileAtomic(
		const QString &sourcePath,
		const QString &absTargetPath) {
	if (sourcePath.isEmpty() || absTargetPath.isEmpty()) {
		return {};
	}
	const auto info = QFileInfo(sourcePath);
	if (!info.exists() || !info.isFile() || info.size() <= 0) {
		return {};
	}
	const auto dir = QFileInfo(absTargetPath).absolutePath();
	if (!QDir().mkpath(dir)) {
		return {};
	}
	const auto tempPath = absTargetPath
		+ u".%1.part"_q.arg(++gTempFileCounter);
	QFile::remove(tempPath);
	if (!QFile::copy(sourcePath, tempPath)) {
		QFile::remove(tempPath);
		return {};
	}
	QFile::remove(absTargetPath);
	if (!QFile::rename(tempPath, absTargetPath)) {
		QFile::remove(tempPath);
		return {};
	}
	return absTargetPath;
}

void SaveBytesAsync(
		ID recordId,
		uint64 generation,
		const QString &relPath,
		const QByteArray &bytes,
		bool isThumb,
		bool finishCapture,
		uint64 captureToken = 0) {
	if (bytes.isEmpty() || generation != AyuArchive::generation()) {
		if (finishCapture) {
			CleanupCapture(recordId, captureToken);
		}
		return;
	}
	const auto absPath = AyuArchive::absolutePath(relPath);
	const auto byteSize = int64(bytes.size());
	crl::async([=] {
		if (generation != AyuArchive::generation()) {
			return;
		}
		const auto saved = WriteBytesAtomic(absPath, bytes);
		if (saved.isEmpty()) {
			crl::on_main([=] {
				if (finishCapture) {
					CleanupCapture(recordId, captureToken);
				}
			});
			return;
		}
		if (isThumb) {
			AyuArchive::updateMediaPaths(
				recordId,
				generation,
				QString(),
				0,
				relPath);
		} else {
			AyuArchive::updateMediaPaths(
				recordId,
				generation,
				relPath,
				byteSize,
				QString());
		}
		if (finishCapture) {
			crl::on_main([=] {
				CleanupCapture(recordId, captureToken);
			});
		}
	});
}

void CopyFileAsync(
		ID recordId,
		uint64 generation,
		const QString &sourcePath,
		const QString &relPath,
		bool finishCapture,
		uint64 captureToken = 0) {
	if (sourcePath.isEmpty() || generation != AyuArchive::generation()) {
		if (finishCapture) {
			CleanupCapture(recordId, captureToken);
		}
		return;
	}
	const auto absPath = AyuArchive::absolutePath(relPath);
	crl::async([=] {
		if (generation != AyuArchive::generation()) {
			return;
		}
		const auto saved = CopyFileAtomic(sourcePath, absPath);
		if (!saved.isEmpty()) {
			const auto size = QFileInfo(saved).size();
			AyuArchive::updateMediaPaths(
				recordId,
				generation,
				relPath,
				size,
				QString());
		}
		if (finishCapture) {
			crl::on_main([=] {
				CleanupCapture(recordId, captureToken);
			});
		}
	});
}

bool SaveThumbFromImage(
		ID recordId,
		uint64 generation,
		ID userId,
		ID dialogId,
		Image *image) {
	if (!image || image->isNull()) {
		return false;
	}
	const auto bytes = EncodeJpeg(image->original(), 82);
	if (bytes.isEmpty()) {
		return false;
	}
	const auto relPath = AyuArchive::relativeMediaPath(
		userId,
		dialogId,
		u"t_%1.jpg"_q.arg(recordId));
	SaveBytesAsync(recordId, generation, relPath, bytes, true, false);
	return true;
}

void SavePhotoFallbackThumbsFromCache(
		ID recordId,
		uint64 generation,
		not_null<Main::Session*> session,
		const QString &thumbRelPath,
		const Storage::Cache::Key &bestKey,
		const Storage::Cache::Key &smallKey,
		const Storage::Cache::Key &thumbKey) {
	const auto trySmall = [=] {
		if (!smallKey.valid()
			|| smallKey == bestKey
			|| smallKey == thumbKey) {
			return;
		}
		session->data().cache().get(
			smallKey,
			crl::guard(session, [=](QByteArray &&bytes) {
				if (generation != AyuArchive::generation()) {
					return;
				}
				const auto cleaned = StripPartialPrefix(bytes);
				if (IsValidImageBytes(cleaned)) {
					SaveBytesAsync(
						recordId,
						generation,
						thumbRelPath,
						cleaned,
						true,
						false);
				}
			}));
	};
	if (thumbKey.valid() && thumbKey != bestKey) {
		session->data().cache().get(
			thumbKey,
			crl::guard(session, [=](QByteArray &&bytes) {
				if (generation != AyuArchive::generation()) {
					return;
				}
				const auto cleaned = StripPartialPrefix(bytes);
				if (IsValidImageBytes(cleaned)) {
					SaveBytesAsync(
						recordId,
						generation,
						thumbRelPath,
						cleaned,
						true,
						false);
					return;
				}
				trySmall();
			}));
	} else {
		trySmall();
	}
}

void FinalizeTempFile(
		ID recordId,
		uint64 generation,
		uint64 captureToken,
		const QString &tempPath,
		const QString &relPath) {
	if (!IsCaptureStillValid(recordId, generation, captureToken)) {
		RemoveTempFile(tempPath);
		return;
	}
	const auto it = gActiveCaptures.find(recordId);
	if (it != gActiveCaptures.end() && it->second->token == captureToken) {
		it->second->tempPath.clear();
	}
	const auto absTarget = AyuArchive::absolutePath(relPath);
	crl::async([=] {
		if (generation != AyuArchive::generation()) {
			RemoveTempFile(tempPath);
		} else {
			const auto info = QFileInfo(tempPath);
			if (!info.exists() || !info.isFile() || info.size() <= 0) {
				RemoveTempFile(tempPath);
			} else {
				const auto dir = QFileInfo(absTarget).absolutePath();
				QDir().mkpath(dir);
				QFile::remove(absTarget);
				if (QFile::rename(tempPath, absTarget)) {
					const auto savedSize = QFileInfo(absTarget).size();
					if (savedSize > 0) {
						AyuArchive::updateMediaPaths(
							recordId,
							generation,
							relPath,
							savedSize,
							QString());
					} else {
						QFile::remove(absTarget);
					}
				} else {
					RemoveTempFile(tempPath);
				}
			}
		}
		crl::on_main([=] {
			CleanupCapture(recordId, captureToken);
		});
	});
}

void FinalizeLoaderResult(
		ID recordId,
		uint64 generation,
		uint64 captureToken,
		const QString &tempPath,
		const QString &relPath,
		const QByteArray &inMemoryBytes,
		bool validateImage) {
	if (!IsCaptureStillValid(recordId, generation, captureToken)) {
		RemoveTempFile(tempPath);
		return;
	}
	const auto info = QFileInfo(tempPath);
	if (info.exists() && info.isFile() && info.size() > 0) {
		FinalizeTempFile(
			recordId,
			generation,
			captureToken,
			tempPath,
			relPath);
		return;
	}
	RemoveTempFile(tempPath);
	if (!inMemoryBytes.isEmpty()) {
		if (validateImage) {
			const auto cleaned = StripPartialPrefix(inMemoryBytes);
			if (IsValidImageBytes(cleaned)) {
				SaveBytesAsync(
					recordId,
					generation,
					relPath,
					cleaned,
					false,
					true,
					captureToken);
				return;
			}
		} else {
			SaveBytesAsync(
				recordId,
				generation,
				relPath,
				inMemoryBytes,
				false,
				true,
				captureToken);
			return;
		}
	}
	CleanupCapture(recordId, captureToken);
}

void CapturePhoto(
		ID recordId,
		uint64 generation,
		ID userId,
		ID dialogId,
		not_null<HistoryItem*> item,
		not_null<PhotoData*> photo) {
	const auto relPath = AyuArchive::relativeMediaPath(
		userId,
		dialogId,
		u"m_%1.jpg"_q.arg(recordId));
	const auto thumbRelPath = AyuArchive::relativeMediaPath(
		userId,
		dialogId,
		u"t_%1.jpg"_q.arg(recordId));

	const auto bestSize = BestPhotoSize(photo);
	const auto &bestLoc = photo->location(bestSize);
	const auto &smallLoc = photo->location(Data::PhotoSize::Small);
	const auto &thumbLoc = photo->location(Data::PhotoSize::Thumbnail);
	const auto byteSize = photo->imageByteSize(bestSize);
	const auto bestKey = bestLoc.file().cacheKey();
	const auto smallKey = smallLoc.file().cacheKey();
	const auto thumbKey = thumbLoc.file().cacheKey();

	auto thumbScheduled = false;
	auto view = photo->activeMediaView();
	if (view) {
		const auto rawBytes = view->imageBytes(bestSize);
		if (!rawBytes.isEmpty()) {
			const auto isPartial = IsPartialCacheData(rawBytes);
			const auto cleaned = StripPartialPrefix(rawBytes);
			if (IsValidImageBytes(cleaned)) {
				if (!isPartial) {
					SaveBytesAsync(
						recordId,
						generation,
						relPath,
						cleaned,
						false,
						false);
					return;
				}
				SaveBytesAsync(
					recordId,
					generation,
					thumbRelPath,
					cleaned,
					true,
					false);
				thumbScheduled = true;
			}
		}
		if (const auto large = view->image(bestSize)) {
			const auto encoded = EncodeJpeg(large->original(), 92);
			if (!encoded.isEmpty()) {
				SaveBytesAsync(
					recordId,
					generation,
					relPath,
					encoded,
					false,
					false);
				return;
			}
		}
		if (!thumbScheduled) {
			if (const auto thumb = view->image(Data::PhotoSize::Thumbnail)) {
				thumbScheduled = SaveThumbFromImage(
					recordId,
					generation,
					userId,
					dialogId,
					thumb);
			} else if (const auto small = view->image(Data::PhotoSize::Small)) {
				thumbScheduled = SaveThumbFromImage(
					recordId,
					generation,
					userId,
					dialogId,
					small);
			} else if (const auto inlineThumb = view->thumbnailInline()) {
				thumbScheduled = SaveThumbFromImage(
					recordId,
					generation,
					userId,
					dialogId,
					inlineThumb);
			}
		}
	}

	const auto &fileLoc = photo->location(true);
	if (!fileLoc.isEmpty() && !fileLoc.inMediaCache() && fileLoc.accessEnable()) {
		const auto sourcePath = fileLoc.name();
		fileLoc.accessDisable();
		if (!sourcePath.isEmpty()) {
			CopyFileAsync(recordId, generation, sourcePath, relPath, false);
			return;
		}
	}

	const auto session = &item->history()->session();
	const auto origin = Data::FileOrigin(item->fullId());
	const auto captureToken = NextCaptureToken();
	const auto absPath = AyuArchive::absolutePath(relPath);
	const auto tempPath = absPath + u".%1.part"_q.arg(captureToken);
	const auto downloadLoc = bestLoc.file();

	auto capture = std::make_unique<ActiveCapture>();
	capture->recordId = recordId;
	capture->userId = userId;
	capture->dialogId = dialogId;
	capture->generation = generation;
	capture->token = captureToken;
	capture->tempPath = tempPath;
	capture->finalRelPath = relPath;
	capture->photoView = view ? view : photo->createMediaView();
	capture->timeout = std::make_unique<base::Timer>([=] {
		CleanupCapture(recordId, captureToken);
	});
	capture->timeout->callOnce(kPhotoWaitTimeout);

	const auto startCloudLoad = [=] {
		if (!IsCaptureStillValid(recordId, generation, captureToken)) {
			return;
		}
		if (!downloadLoc.valid()) {
			CleanupCapture(recordId, captureToken);
			return;
		}
		if (const auto inMemory = std::get_if<InMemoryLocation>(
				&downloadLoc.data)) {
			const auto cleaned = StripPartialPrefix(inMemory->bytes);
			if (IsValidImageBytes(cleaned)) {
				SaveBytesAsync(
					recordId,
					generation,
					relPath,
					cleaned,
					false,
					true,
					captureToken);
				return;
			}
			CleanupCapture(recordId, captureToken);
			return;
		}
		const auto it = gActiveCaptures.find(recordId);
		if (it == gActiveCaptures.end()) {
			return;
		}
		QDir().mkpath(QFileInfo(absPath).absolutePath());
		RemoveTempFile(tempPath);
		auto loader = CreateFileLoader(
			session,
			downloadLoc,
			origin,
			tempPath,
			byteSize,
			byteSize,
			UnknownFileLocation,
			LoadToFileOnly,
			LoadFromCloudOrLocal,
			false,
			Data::kImageCacheTag);
		const auto rawLoader = loader.get();
		it->second->loader = std::move(loader);
		rawLoader->updates(
		) | rpl::on_next_error_done([] {
		}, [=](FileLoader::Error) {
			crl::on_main(session, [=] {
				CleanupCapture(recordId, captureToken);
			});
		}, [=] {
			if (rawLoader->cancelled()) {
				return;
			}
			const auto inMemoryBytes = rawLoader->bytes();
			crl::on_main(session, [=] {
				FinalizeLoaderResult(
					recordId,
					generation,
					captureToken,
					tempPath,
					relPath,
					inMemoryBytes,
					true);
			});
		}, it->second->lifetime);
		rawLoader->start();
	};

	gActiveCaptures.emplace(recordId, std::move(capture));

	if (bestKey.valid()) {
		photo->owner().cache().get(
			bestKey,
			crl::guard(session, [=](QByteArray &&bytes) {
				if (!IsCaptureStillValid(recordId, generation, captureToken)) {
					return;
				}
				auto hasThumb = thumbScheduled;
				if (!bytes.isEmpty()) {
					const auto isPartial = IsPartialCacheData(bytes);
					const auto cleaned = StripPartialPrefix(bytes);
					if (IsValidImageBytes(cleaned)) {
						if (!isPartial) {
							SaveBytesAsync(
								recordId,
								generation,
								relPath,
								cleaned,
								false,
								true,
								captureToken);
							return;
						}
						if (!hasThumb) {
							SaveBytesAsync(
								recordId,
								generation,
								thumbRelPath,
								cleaned,
								true,
								false);
							hasThumb = true;
						}
					}
				}
				if (!hasThumb) {
					SavePhotoFallbackThumbsFromCache(
						recordId,
						generation,
						session,
						thumbRelPath,
						bestKey,
						smallKey,
						thumbKey);
				}
				startCloudLoad();
			}));
	} else {
		if (!thumbScheduled) {
			SavePhotoFallbackThumbsFromCache(
				recordId,
				generation,
				session,
				thumbRelPath,
				bestKey,
				smallKey,
				thumbKey);
		}
		startCloudLoad();
	}
}

void CaptureDocumentThumbnail(
		ID recordId,
		uint64 generation,
		ID userId,
		ID dialogId,
		not_null<Main::Session*> session,
		not_null<DocumentData*> document,
		Data::DocumentMedia *activeView) {
	if (activeView) {
		if (const auto good = activeView->goodThumbnail()) {
			SaveThumbFromImage(recordId, generation, userId, dialogId, good);
			return;
		}
		if (const auto thumb = activeView->thumbnail()) {
			SaveThumbFromImage(recordId, generation, userId, dialogId, thumb);
			return;
		}
		if (const auto inlineThumb = activeView->thumbnailInline()) {
			SaveThumbFromImage(
				recordId,
				generation,
				userId,
				dialogId,
				inlineThumb);
			return;
		}
	}
	const auto thumbKey = document->thumbnailLocation().file().cacheKey();
	if (thumbKey.valid()) {
		const auto thumbRelPath = AyuArchive::relativeMediaPath(
			userId,
			dialogId,
			u"t_%1.jpg"_q.arg(recordId));
		document->owner().cache().get(
			thumbKey,
			crl::guard(session, [=](QByteArray &&bytes) {
				if (generation != AyuArchive::generation()) {
					return;
				}
				const auto cleaned = StripPartialPrefix(bytes);
				if (IsValidImageBytes(cleaned)) {
					SaveBytesAsync(
						recordId,
						generation,
						thumbRelPath,
						cleaned,
						true,
						false);
				}
			}));
	}
}

void CaptureDocument(
		ID recordId,
		uint64 generation,
		ID userId,
		ID dialogId,
		not_null<HistoryItem*> item,
		not_null<DocumentData*> document,
		const AyuArchive::MediaMeta &meta,
		bool forceCloudDownload) {
	const auto session = &item->history()->session();
	const auto origin = Data::FileOrigin(item->fullId());
	const auto ext = SafeExtension(meta.fileName, meta.mimeType, meta.kind);
	const auto relPath = AyuArchive::relativeMediaPath(
		userId,
		dialogId,
		u"m_%1.%2"_q.arg(recordId).arg(ext));
	const auto captureToken = NextCaptureToken();
	const auto absPath = AyuArchive::absolutePath(relPath);
	const auto tempPath = absPath + u".%1.part"_q.arg(captureToken);

	auto view = document->activeMediaView();
	CaptureDocumentThumbnail(
		recordId,
		generation,
		userId,
		dialogId,
		session,
		document,
		view.get());

	const auto &loc = document->location(true);
	if (!loc.isEmpty() && !loc.inMediaCache() && loc.accessEnable()) {
		const auto sourcePath = loc.name();
		loc.accessDisable();
		if (!sourcePath.isEmpty()) {
			CopyFileAsync(recordId, generation, sourcePath, relPath, false);
			return;
		}
	}

	if (view && !view->bytes().isEmpty()) {
		SaveBytesAsync(
			recordId,
			generation,
			relPath,
			view->bytes(),
			false,
			false);
		return;
	}

	const auto allowCloud = forceCloudDownload
		|| (document->size > 0 && document->size <= kMaxAutoCloudBytes);
	const auto docSize = document->size;
	const auto docId = document->id;
	const auto docCacheKey = document->cacheKey();
	const auto docLocationType = document->locationType();
	const auto docCacheTag = document->cacheTag();
	const auto docRemoteLocation = document->videoPreloadLocation();
	const auto hasRemote = document->hasRemoteLocation();

	auto capture = std::make_unique<ActiveCapture>();
	capture->recordId = recordId;
	capture->userId = userId;
	capture->dialogId = dialogId;
	capture->generation = generation;
	capture->token = captureToken;
	capture->tempPath = tempPath;
	capture->finalRelPath = relPath;
	capture->documentView = view ? view : document->createMediaView();
	capture->timeout = std::make_unique<base::Timer>([=] {
		CleanupCapture(recordId, captureToken);
	});
	capture->timeout->callOnce(kDocWaitTimeout);
	gActiveCaptures.emplace(recordId, std::move(capture));

	const auto startCloudLoader = [=] {
		if (!IsCaptureStillValid(recordId, generation, captureToken)) {
			return;
		}
		if (!allowCloud || !hasRemote || !docRemoteLocation.valid() || docSize <= 0) {
			CleanupCapture(recordId, captureToken);
			return;
		}
		const auto it = gActiveCaptures.find(recordId);
		if (it == gActiveCaptures.end()) {
			return;
		}
		QDir().mkpath(QFileInfo(absPath).absolutePath());
		RemoveTempFile(tempPath);
		auto loader = std::make_unique<mtpFileLoader>(
			session,
			docRemoteLocation,
			origin,
			docLocationType,
			tempPath,
			docSize,
			docSize,
			LoadToFileOnly,
			LoadFromCloudOrLocal,
			false,
			docCacheTag);
		const auto rawLoader = loader.get();
		it->second->loader = std::move(loader);
		rawLoader->updates(
		) | rpl::on_next_error_done([] {
		}, [=](FileLoader::Error) {
			crl::on_main(session, [=] {
				CleanupCapture(recordId, captureToken);
			});
		}, [=] {
			if (rawLoader->cancelled()) {
				return;
			}
			const auto inMemoryBytes = rawLoader->bytes();
			crl::on_main(session, [=] {
				FinalizeLoaderResult(
					recordId,
					generation,
					captureToken,
					tempPath,
					relPath,
					inMemoryBytes,
					false);
			});
		}, it->second->lifetime);
		rawLoader->start();
	};

	const auto tryStreamingCache = [=] {
		if (!IsCaptureStillValid(recordId, generation, captureToken)) {
			return;
		}
		const auto it = gActiveCaptures.find(recordId);
		if (it == gActiveCaptures.end()) {
			return;
		}
		const auto activeView = it->second->documentView;
		const auto docPtr = activeView ? activeView->owner().get() : nullptr;
		if (!docPtr || docSize <= 0) {
			startCloudLoader();
			return;
		}
		auto reader = docPtr->owner().streaming().sharedReader(
			docPtr,
			origin,
			true);
		if (!reader
			|| !reader->fullInCache()
			|| reader->size() != docSize) {
			startCloudLoader();
			return;
		}
		QDir().mkpath(QFileInfo(absPath).absolutePath());
		RemoveTempFile(tempPath);
		auto loader = std::make_unique<Storage::StreamedFileDownloader>(
			session,
			docId,
			docPtr->getDC(),
			origin,
			docCacheKey,
			std::nullopt,
			std::move(reader),
			tempPath,
			docSize,
			docLocationType,
			LoadToFileOnly,
			LoadFromCloudOrLocal,
			false,
			docCacheTag);
		const auto rawLoader = loader.get();
		it->second->loader = std::move(loader);
		rawLoader->updates(
		) | rpl::on_next_error_done([] {
		}, [=](FileLoader::Error) {
			crl::on_main(session, [=] {
				startCloudLoader();
			});
		}, [=] {
			if (rawLoader->cancelled()) {
				return;
			}
			const auto inMemoryBytes = rawLoader->bytes();
			crl::on_main(session, [=] {
				FinalizeLoaderResult(
					recordId,
					generation,
					captureToken,
					tempPath,
					relPath,
					inMemoryBytes,
					false);
			});
		}, it->second->lifetime);
		rawLoader->start();
	};

	if (docCacheKey.valid()) {
		document->owner().cache().get(
			docCacheKey,
			crl::guard(session, [=](QByteArray &&bytes) {
				if (!IsCaptureStillValid(recordId, generation, captureToken)) {
					return;
				}
				if (!bytes.isEmpty() && !IsPartialCacheData(bytes)) {
					SaveBytesAsync(
						recordId,
						generation,
						relPath,
						bytes,
						false,
						true,
						captureToken);
					return;
				}
				tryStreamingCache();
			}));
	} else {
		tryStreamingCache();
	}
}

[[nodiscard]] QByteArray ReadAllFile(const QString &absPath) {
	if (absPath.isEmpty()) {
		return {};
	}
	auto file = QFile(absPath);
	if (!file.open(QIODevice::ReadOnly)) {
		return {};
	}
	return file.readAll();
}

[[nodiscard]] ImageWithLocation LoadThumbFromPath(const QString &absPath) {
	const auto bytes = StripPartialPrefix(ReadAllFile(absPath));
	if (bytes.isEmpty()) {
		return {};
	}
	auto image = Images::Read({ .content = bytes }).image;
	if (image.isNull()) {
		return {};
	}
	if (image.width() > kMaxThumbSide || image.height() > kMaxThumbSide) {
		image = image.scaled(
			kMaxThumbSide,
			kMaxThumbSide,
			Qt::KeepAspectRatio,
			Qt::SmoothTransformation);
	}
	return Images::FromImageInMemory(image, "JPG", QByteArray());
}

[[nodiscard]] PhotoData *CreateLocalPhotoFromPath(
		not_null<History*> history,
		uint64 syntheticId,
		TimeId date,
		const QString &absPath) {
	const auto bytes = StripPartialPrefix(ReadAllFile(absPath));
	if (bytes.isEmpty()) {
		return nullptr;
	}
	const auto image = Images::Read({ .content = bytes }).image;
	if (image.isNull()) {
		return nullptr;
	}
	const auto large = Images::FromImageInMemory(image, "JPG", bytes);
	auto thumbImage = image;
	if (thumbImage.width() > kMaxThumbSide
		|| thumbImage.height() > kMaxThumbSide) {
		thumbImage = thumbImage.scaled(
			kMaxThumbSide,
			kMaxThumbSide,
			Qt::KeepAspectRatio,
			Qt::SmoothTransformation);
	}
	const auto thumb = Images::FromImageInMemory(
		thumbImage,
		"JPG",
		QByteArray());
	return history->owner().photo(
		PhotoId(syntheticId),
		0,
		QByteArray(),
		date,
		0,
		false,
		QByteArray(),
		thumb,
		thumb,
		large,
		ImageWithLocation{},
		ImageWithLocation{},
		0);
}

[[nodiscard]] QString FallbackLabelForMedia(const AyuArchive::MediaMeta &meta) {
	switch (meta.kind) {
	case AyuArchive::MediaKind::Photo:
		return tr::ayu_ArchiveMediaFallbackPhoto(tr::now);
	case AyuArchive::MediaKind::Video:
		return meta.fileName.isEmpty()
			? tr::ayu_ArchiveMediaFallbackVideo(tr::now)
			: tr::ayu_ArchiveMediaFallbackVideo(tr::now)
				+ u": "_q
				+ meta.fileName;
	case AyuArchive::MediaKind::Voice:
		return tr::ayu_ArchiveMediaFallbackVoice(tr::now);
	case AyuArchive::MediaKind::VideoNote:
		return tr::ayu_ArchiveMediaFallbackVideoNote(tr::now);
	case AyuArchive::MediaKind::Animation:
		return tr::ayu_ArchiveMediaFallbackAnimation(tr::now);
	case AyuArchive::MediaKind::Sticker:
		return meta.stickerAlt.isEmpty()
			? tr::ayu_ArchiveMediaFallbackSticker(tr::now)
			: tr::ayu_ArchiveMediaFallbackSticker(tr::now)
				+ u" "_q
				+ meta.stickerAlt;
	case AyuArchive::MediaKind::Audio:
		return meta.fileName.isEmpty()
			? tr::ayu_ArchiveMediaFallbackAudio(tr::now)
			: tr::ayu_ArchiveMediaFallbackAudio(tr::now)
				+ u": "_q
				+ meta.fileName;
	case AyuArchive::MediaKind::Document:
		return meta.fileName.isEmpty()
			? tr::ayu_ArchiveMediaFallbackDocument(tr::now)
			: tr::ayu_ArchiveMediaFallbackDocument(tr::now)
				+ u": "_q
				+ meta.fileName;
	default:
		return {};
	}
}

void AppendTag(QString &target, const QString &tag) {
	if (tag.isEmpty()) {
		return;
	}
	if (!target.isEmpty()) {
		target += u" · "_q;
	}
	target += tag;
}

} // namespace

void captureItemMedia(
		ID recordId,
		uint64 generation,
		not_null<HistoryItem*> item,
		bool forceCloudDownload) {
	if (recordId <= 0 || generation != AyuArchive::generation()) {
		return;
	}
	const auto media = item->media();
	if (!media) {
		return;
	}
	CleanupCapture(recordId);

	const auto userId = ID(
		item->history()->session().userId().bare & PeerId::kChatTypeMask);
	const auto dialogId = getDialogIdFromPeer(item->history()->peer);
	if (const auto photo = media->photo()) {
		CapturePhoto(recordId, generation, userId, dialogId, item, photo);
	} else if (const auto document = media->document()) {
		const auto meta = AyuArchive::ExtractMediaMeta(item);
		CaptureDocument(
			recordId,
			generation,
			userId,
			dialogId,
			item,
			document,
			meta,
			forceCloudDownload);
	}
}

std::string extractMediaCacheJson(not_null<HistoryItem*> item) {
	const auto media = item->media();
	if (!media) {
		return {};
	}
	const auto fullId = item->fullId();
	if (const auto photo = media->photo()) {
		auto j = nlohmann::json::object();
		j["kind"] = int(AyuArchive::MediaKind::Photo);
		j["peerId"] = uint64(fullId.peer.value);
		j["msgId"] = int(fullId.msg.bare);
		const auto bestSize = BestPhotoSize(photo);
		const auto &bestLoc = photo->location(bestSize);
		const auto &smallLoc = photo->location(Data::PhotoSize::Small);
		const auto &thumbLoc = photo->location(Data::PhotoSize::Thumbnail);
		j["byteSize"] = int64(photo->imageByteSize(bestSize));
		WriteCacheKey(j, "cacheKeyH", "cacheKeyL", bestLoc.file().cacheKey());
		WriteCacheKey(j, "smallKeyH", "smallKeyL", smallLoc.file().cacheKey());
		WriteCacheKey(j, "thumbKeyH", "thumbKeyL", thumbLoc.file().cacheKey());
		const auto &fileLoc = photo->location(true);
		if (!fileLoc.isEmpty()
			&& !fileLoc.inMediaCache()
			&& fileLoc.accessEnable()) {
			const auto path = fileLoc.name();
			fileLoc.accessDisable();
			if (!path.isEmpty()) {
				j["localPath"] = path.toStdString();
			}
		}
		if (bestLoc.file().valid()) {
			const auto serialized = bestLoc.file().serialize();
			if (!serialized.isEmpty()) {
				j["photoLoc"] = serialized.toBase64().toStdString();
			}
		}
		return j.dump();
	}
	if (const auto document = media->document()) {
		auto j = nlohmann::json::object();
		const auto meta = AyuArchive::ExtractMediaMeta(item);
		j["kind"] = int(meta.kind);
		j["peerId"] = uint64(fullId.peer.value);
		j["msgId"] = int(fullId.msg.bare);
		j["docId"] = uint64(document->id);
		j["dcId"] = int(document->getDC());
		j["size"] = int64(document->size);
		j["locationType"] = int(document->locationType());
		j["cacheTag"] = int(document->cacheTag());
		WriteCacheKey(j, "cacheKeyH", "cacheKeyL", document->cacheKey());
		WriteCacheKey(
			j,
			"thumbKeyH",
			"thumbKeyL",
			document->thumbnailLocation().file().cacheKey());
		const auto &loc = document->location(true);
		if (!loc.isEmpty() && !loc.inMediaCache() && loc.accessEnable()) {
			const auto path = loc.name();
			loc.accessDisable();
			if (!path.isEmpty()) {
				j["localPath"] = path.toStdString();
			}
		}
		if (document->hasRemoteLocation()) {
			const auto remote = document->videoPreloadLocation();
			if (remote.valid()) {
				const auto serialized = remote.serialize();
				if (!serialized.isEmpty()) {
					j["docLoc"] = serialized.toBase64().toStdString();
				}
			}
		}
		return j.dump();
	}
	return {};
}

void captureFromCachedMeta(
		ID recordId,
		uint64 generation,
		not_null<Main::Session*> session,
		ID dialogId,
		const AyuArchive::MediaMeta &meta,
		const std::string &mediaCacheJson) {
	if (recordId <= 0
		|| generation != AyuArchive::generation()
		|| meta.kind == AyuArchive::MediaKind::None
		|| mediaCacheJson.empty()) {
		return;
	}
	auto j = nlohmann::json();
	try {
		j = nlohmann::json::parse(mediaCacheJson);
	} catch (...) {
		return;
	}

	CleanupCapture(recordId);

	const auto userId = ID(session->userId().bare & PeerId::kChatTypeMask);
	const auto peerIdVal = j.value("peerId", uint64(0));
	const auto msgIdVal = j.value("msgId", 0);
	const auto origin = (peerIdVal != 0 && msgIdVal != 0)
		? Data::FileOrigin(FullMsgId(PeerId(peerIdVal), MsgId(msgIdVal)))
		: Data::FileOrigin();
	const auto localPath = QString::fromStdString(
		j.value("localPath", std::string()));
	const auto forceCloud = (meta.ttlSeconds > 0 || meta.isViewOnce);

	if (meta.kind == AyuArchive::MediaKind::Photo) {
		const auto relPath = AyuArchive::relativeMediaPath(
			userId,
			dialogId,
			u"m_%1.jpg"_q.arg(recordId));
		const auto thumbRelPath = AyuArchive::relativeMediaPath(
			userId,
			dialogId,
			u"t_%1.jpg"_q.arg(recordId));
		const auto bestKey = ReadCacheKey(j, "cacheKeyH", "cacheKeyL");
		const auto smallKey = ReadCacheKey(j, "smallKeyH", "smallKeyL");
		const auto thumbKey = ReadCacheKey(j, "thumbKeyH", "thumbKeyL");
		const auto byteSize = j.value("byteSize", int64(0));
		const auto photoLocB64 = j.value("photoLoc", std::string());
		const auto downloadLoc = !photoLocB64.empty()
			? DownloadLocation::FromSerialized(
				QByteArray::fromBase64(QByteArray::fromStdString(photoLocB64)))
			: std::optional<DownloadLocation>();

		if (!localPath.isEmpty()) {
			const auto info = QFileInfo(localPath);
			if (info.exists() && info.isFile() && info.size() > 0) {
				CopyFileAsync(recordId, generation, localPath, relPath, false);
				return;
			}
		}

		const auto captureToken = NextCaptureToken();
		const auto absPath = AyuArchive::absolutePath(relPath);
		const auto tempPath = absPath + u".%1.part"_q.arg(captureToken);
		auto capture = std::make_unique<ActiveCapture>();
		capture->recordId = recordId;
		capture->userId = userId;
		capture->dialogId = dialogId;
		capture->generation = generation;
		capture->token = captureToken;
		capture->tempPath = tempPath;
		capture->finalRelPath = relPath;
		capture->timeout = std::make_unique<base::Timer>([=] {
			CleanupCapture(recordId, captureToken);
		});
		capture->timeout->callOnce(kPhotoWaitTimeout);

		const auto startCloudLoad = [=] {
			if (!IsCaptureStillValid(recordId, generation, captureToken)) {
				return;
			}
			if (!downloadLoc || !downloadLoc->valid()) {
				CleanupCapture(recordId, captureToken);
				return;
			}
			if (const auto inMemory = std::get_if<InMemoryLocation>(
					&downloadLoc->data)) {
				const auto cleaned = StripPartialPrefix(inMemory->bytes);
				if (IsValidImageBytes(cleaned)) {
					SaveBytesAsync(
						recordId,
						generation,
						relPath,
						cleaned,
						false,
						true,
						captureToken);
					return;
				}
				CleanupCapture(recordId, captureToken);
				return;
			}
			const auto it = gActiveCaptures.find(recordId);
			if (it == gActiveCaptures.end()) {
				return;
			}
			QDir().mkpath(QFileInfo(absPath).absolutePath());
			RemoveTempFile(tempPath);
			auto loader = CreateFileLoader(
				session,
				*downloadLoc,
				origin,
				tempPath,
				byteSize,
				byteSize,
				UnknownFileLocation,
				LoadToFileOnly,
				LoadFromCloudOrLocal,
				false,
				Data::kImageCacheTag);
			const auto rawLoader = loader.get();
			it->second->loader = std::move(loader);
			rawLoader->updates(
			) | rpl::on_next_error_done([] {
			}, [=](FileLoader::Error) {
				crl::on_main(session, [=] {
					CleanupCapture(recordId, captureToken);
				});
			}, [=] {
				if (rawLoader->cancelled()) {
					return;
				}
				const auto inMemoryBytes = rawLoader->bytes();
				crl::on_main(session, [=] {
					FinalizeLoaderResult(
						recordId,
						generation,
						captureToken,
						tempPath,
						relPath,
						inMemoryBytes,
						true);
				});
			}, it->second->lifetime);
			rawLoader->start();
		};

		gActiveCaptures.emplace(recordId, std::move(capture));

		if (bestKey.valid()) {
			session->data().cache().get(
				bestKey,
				crl::guard(session, [=](QByteArray &&bytes) {
					if (!IsCaptureStillValid(
							recordId,
							generation,
							captureToken)) {
						return;
					}
					auto hasThumb = false;
					if (!bytes.isEmpty()) {
						const auto isPartial = IsPartialCacheData(bytes);
						const auto cleaned = StripPartialPrefix(bytes);
						if (IsValidImageBytes(cleaned)) {
							if (!isPartial) {
								SaveBytesAsync(
									recordId,
									generation,
									relPath,
									cleaned,
									false,
									true,
									captureToken);
								return;
							}
							SaveBytesAsync(
								recordId,
								generation,
								thumbRelPath,
								cleaned,
								true,
								false);
							hasThumb = true;
						}
					}
					if (!hasThumb) {
						SavePhotoFallbackThumbsFromCache(
							recordId,
							generation,
							session,
							thumbRelPath,
							bestKey,
							smallKey,
							thumbKey);
					}
					startCloudLoad();
				}));
		} else {
			SavePhotoFallbackThumbsFromCache(
				recordId,
				generation,
				session,
				thumbRelPath,
				bestKey,
				smallKey,
				thumbKey);
			startCloudLoad();
		}
		return;
	}

	const auto ext = SafeExtension(meta.fileName, meta.mimeType, meta.kind);
	const auto relPath = AyuArchive::relativeMediaPath(
		userId,
		dialogId,
		u"m_%1.%2"_q.arg(recordId).arg(ext));
	const auto thumbRelPath = AyuArchive::relativeMediaPath(
		userId,
		dialogId,
		u"t_%1.jpg"_q.arg(recordId));
	const auto docId = j.value("docId", uint64(0));
	const auto dcId = MTP::DcId(j.value("dcId", 0));
	const auto docSize = j.value("size", int64(0));
	const auto docLocationType = static_cast<LocationType>(
		j.value("locationType", int(UnknownFileLocation)));
	const auto docCacheTag = uint8(j.value("cacheTag", 0));
	const auto docCacheKey = ReadCacheKey(j, "cacheKeyH", "cacheKeyL");
	const auto thumbKey = ReadCacheKey(j, "thumbKeyH", "thumbKeyL");
	const auto docLocB64 = j.value("docLoc", std::string());
	const auto docRemoteLocation = !docLocB64.empty()
		? StorageFileLocation::FromSerialized(
			QByteArray::fromBase64(QByteArray::fromStdString(docLocB64)))
		: std::optional<StorageFileLocation>();
	const auto allowCloud = forceCloud
		|| (docSize > 0 && docSize <= kMaxAutoCloudBytes);

	if (thumbKey.valid()) {
		session->data().cache().get(
			thumbKey,
			crl::guard(session, [=](QByteArray &&bytes) {
				if (generation != AyuArchive::generation()) {
					return;
				}
				const auto cleaned = StripPartialPrefix(bytes);
				if (IsValidImageBytes(cleaned)) {
					SaveBytesAsync(
						recordId,
						generation,
						thumbRelPath,
						cleaned,
						true,
						false);
				}
			}));
	}

	if (!localPath.isEmpty()) {
		const auto info = QFileInfo(localPath);
		if (info.exists() && info.isFile() && info.size() > 0) {
			CopyFileAsync(recordId, generation, localPath, relPath, false);
			return;
		}
	}

	const auto captureToken = NextCaptureToken();
	const auto absPath = AyuArchive::absolutePath(relPath);
	const auto tempPath = absPath + u".%1.part"_q.arg(captureToken);
	auto capture = std::make_unique<ActiveCapture>();
	capture->recordId = recordId;
	capture->userId = userId;
	capture->dialogId = dialogId;
	capture->generation = generation;
	capture->token = captureToken;
	capture->tempPath = tempPath;
	capture->finalRelPath = relPath;
	capture->timeout = std::make_unique<base::Timer>([=] {
		CleanupCapture(recordId, captureToken);
	});
	capture->timeout->callOnce(kDocWaitTimeout);
	gActiveCaptures.emplace(recordId, std::move(capture));

	const auto startCloudLoader = [=] {
		if (!IsCaptureStillValid(recordId, generation, captureToken)) {
			return;
		}
		if (!allowCloud
			|| !docRemoteLocation
			|| !docRemoteLocation->valid()
			|| docSize <= 0) {
			CleanupCapture(recordId, captureToken);
			return;
		}
		const auto it = gActiveCaptures.find(recordId);
		if (it == gActiveCaptures.end()) {
			return;
		}
		QDir().mkpath(QFileInfo(absPath).absolutePath());
		RemoveTempFile(tempPath);
		auto loader = std::make_unique<mtpFileLoader>(
			session,
			*docRemoteLocation,
			origin,
			docLocationType,
			tempPath,
			docSize,
			docSize,
			LoadToFileOnly,
			LoadFromCloudOrLocal,
			false,
			docCacheTag);
		const auto rawLoader = loader.get();
		it->second->loader = std::move(loader);
		rawLoader->updates(
		) | rpl::on_next_error_done([] {
		}, [=](FileLoader::Error) {
			crl::on_main(session, [=] {
				CleanupCapture(recordId, captureToken);
			});
		}, [=] {
			if (rawLoader->cancelled()) {
				return;
			}
			const auto inMemoryBytes = rawLoader->bytes();
			crl::on_main(session, [=] {
				FinalizeLoaderResult(
					recordId,
					generation,
					captureToken,
					tempPath,
					relPath,
					inMemoryBytes,
					false);
			});
		}, it->second->lifetime);
		rawLoader->start();
	};

	const auto tryStreamingCache = [=] {
		if (!IsCaptureStillValid(recordId, generation, captureToken)) {
			return;
		}
		const auto it = gActiveCaptures.find(recordId);
		if (it == gActiveCaptures.end()) {
			return;
		}
		if (docId != 0 && dcId != 0 && docSize > 0) {
			const auto docPtr = session->data().documentLoaded(
				DocumentId(docId));
			if (docPtr
				&& !docPtr->isNull()
				&& docPtr->hasRemoteLocation()
				&& docPtr->useStreamingLoader()) {
				auto reader = docPtr->owner().streaming().sharedReader(
					docPtr,
					origin,
					true);
				if (reader
					&& reader->fullInCache()
					&& reader->size() == docSize) {
					QDir().mkpath(QFileInfo(absPath).absolutePath());
					RemoveTempFile(tempPath);
					auto loader = std::make_unique<Storage::StreamedFileDownloader>(
						session,
						docId,
						dcId,
						origin,
						docCacheKey,
						std::nullopt,
						std::move(reader),
						tempPath,
						docSize,
						docLocationType,
						LoadToFileOnly,
						LoadFromCloudOrLocal,
						false,
						docCacheTag);
					const auto rawLoader = loader.get();
					it->second->loader = std::move(loader);
					rawLoader->updates(
					) | rpl::on_next_error_done([] {
					}, [=](FileLoader::Error) {
						crl::on_main(session, [=] {
							startCloudLoader();
						});
					}, [=] {
						if (rawLoader->cancelled()) {
							return;
						}
						const auto inMemoryBytes = rawLoader->bytes();
						crl::on_main(session, [=] {
							FinalizeLoaderResult(
								recordId,
								generation,
								captureToken,
								tempPath,
								relPath,
								inMemoryBytes,
								false);
						});
					}, it->second->lifetime);
					rawLoader->start();
					return;
				}
			}
		}
		startCloudLoader();
	};

	if (docCacheKey.valid()) {
		session->data().cache().get(
			docCacheKey,
			crl::guard(session, [=](QByteArray &&bytes) {
				if (!IsCaptureStillValid(recordId, generation, captureToken)) {
					return;
				}
				if (!bytes.isEmpty() && !IsPartialCacheData(bytes)) {
					SaveBytesAsync(
						recordId,
						generation,
						relPath,
						bytes,
						false,
						true,
						captureToken);
					return;
				}
				tryStreamingCache();
			}));
	} else {
		tryStreamingCache();
	}
}

void cancelForSession(ID userId) {
	auto toCancel = std::vector<ID>();
	for (const auto &[id, entry] : gActiveCaptures) {
		if (entry->userId == userId) {
			toCancel.push_back(id);
		}
	}
	for (const auto id : toCancel) {
		CleanupCapture(id);
	}
}

void cancelForDialog(ID userId, ID dialogId) {
	auto toCancel = std::vector<ID>();
	for (const auto &[id, entry] : gActiveCaptures) {
		if (entry->userId == userId && entry->dialogId == dialogId) {
			toCancel.push_back(id);
		}
	}
	for (const auto id : toCancel) {
		CleanupCapture(id);
	}
}

void cancelForRecord(ID recordId) {
	CleanupCapture(recordId);
}

void cancelAll() {
	auto toCancel = std::vector<ID>();
	toCancel.reserve(gActiveCaptures.size());
	for (const auto &[id, entry] : gActiveCaptures) {
		toCancel.push_back(id);
	}
	for (const auto id : toCancel) {
		CleanupCapture(id);
	}
}

[[nodiscard]] DocumentData *CreateLocalDocumentFromPath(
		not_null<History*> history,
		uint64 syntheticId,
		TimeId mediaDate,
		const AyuArchive::MediaMeta &meta,
		const QString &absMediaPath,
		const QString &absThumbPath,
		bool hasThumbFile) {
	auto attributes = QVector<MTPDocumentAttribute>();
	if (!meta.fileName.isEmpty()) {
		attributes.push_back(
			MTP_documentAttributeFilename(MTP_string(meta.fileName)));
	}
	const auto isWebmSticker = (meta.kind == AyuArchive::MediaKind::Sticker)
		&& (meta.mimeType == u"video/webm"_q);
	if (meta.kind == AyuArchive::MediaKind::Video
		|| meta.kind == AyuArchive::MediaKind::VideoNote
		|| isWebmSticker
		|| (meta.kind == AyuArchive::MediaKind::Animation
			&& meta.durationMs > 0)) {
		auto videoFlags = MTPDdocumentAttributeVideo::Flags(0);
		if (meta.kind == AyuArchive::MediaKind::VideoNote) {
			videoFlags |= MTPDdocumentAttributeVideo::Flag::f_round_message;
		}
		videoFlags |= MTPDdocumentAttributeVideo::Flag::f_supports_streaming;
		attributes.push_back(MTP_documentAttributeVideo(
			MTP_flags(videoFlags),
			MTP_double(meta.durationMs / 1000.),
			MTP_int(meta.width),
			MTP_int(meta.height),
			MTPint(),
			MTPdouble(),
			MTPstring(),
			MTPVideoMessageDisplayMetadata()));
	} else if (meta.width > 0 && meta.height > 0) {
		attributes.push_back(MTP_documentAttributeImageSize(
			MTP_int(meta.width),
			MTP_int(meta.height)));
	}
	if (meta.kind == AyuArchive::MediaKind::Animation) {
		attributes.push_back(MTP_documentAttributeAnimated());
	} else if (meta.kind == AyuArchive::MediaKind::Sticker) {
		attributes.push_back(MTP_documentAttributeSticker(
			MTP_flags(0),
			MTP_string(meta.stickerAlt),
			MTP_inputStickerSetEmpty(),
			MTPMaskCoords()));
	} else if (meta.kind == AyuArchive::MediaKind::Voice) {
		auto audioFlags = MTPDdocumentAttributeAudio::Flags(
			MTPDdocumentAttributeAudio::Flag::f_voice);
		if (!meta.waveform5bit.isEmpty()) {
			audioFlags |= MTPDdocumentAttributeAudio::Flag::f_waveform;
		}
		attributes.push_back(MTP_documentAttributeAudio(
			MTP_flags(audioFlags),
			MTP_int(int(meta.durationMs / 1000)),
			MTPstring(),
			MTPstring(),
			meta.waveform5bit.isEmpty()
				? MTPstring()
				: MTP_bytes(meta.waveform5bit)));
	} else if (meta.kind == AyuArchive::MediaKind::Audio) {
		auto audioFlags = MTPDdocumentAttributeAudio::Flags(0);
		if (!meta.songTitle.isEmpty()) {
			audioFlags |= MTPDdocumentAttributeAudio::Flag::f_title;
		}
		if (!meta.songPerformer.isEmpty()) {
			audioFlags |= MTPDdocumentAttributeAudio::Flag::f_performer;
		}
		attributes.push_back(MTP_documentAttributeAudio(
			MTP_flags(audioFlags),
			MTP_int(int(meta.durationMs / 1000)),
			MTP_string(meta.songTitle),
			MTP_string(meta.songPerformer),
			MTPstring()));
	}

	const auto thumb = hasThumbFile
		? LoadThumbFromPath(absThumbPath)
		: ImageWithLocation();
	const auto fileSize = QFileInfo(absMediaPath).size();
	const auto doc = history->owner().document(
		DocumentId(syntheticId),
		0,
		QByteArray(),
		mediaDate,
		attributes,
		meta.mimeType,
		InlineImageLocation(),
		thumb,
		ImageWithLocation(),
		false,
		0,
		fileSize);
	doc->setLocation(Core::FileLocation(absMediaPath));
	return doc;
}

HistoryItem *buildArchivedHistoryItem(
		not_null<History*> history,
		const AyuMessageBase &message,
		PeerData *from,
		TimeId date,
		TextWithEntities &textAndEntities) {
	const auto meta = AyuArchive::DeserializeMediaMeta(
		message.documentSerialized);
	if (meta.kind == AyuArchive::MediaKind::None) {
		return nullptr;
	}

	const auto absMediaPath = AyuArchive::absolutePath(
		QString::fromStdString(message.mediaPath));
	const auto absThumbPath = AyuArchive::absolutePath(
		QString::fromStdString(message.hqThumbPath));
	const auto hasMediaFile = !absMediaPath.isEmpty()
		&& QFileInfo::exists(absMediaPath)
		&& (QFileInfo(absMediaPath).size() > 0);
	const auto hasThumbFile = !absThumbPath.isEmpty()
		&& QFileInfo::exists(absThumbPath)
		&& (QFileInfo(absThumbPath).size() > 0);

	const auto mediaDate = TimeId(message.date
		? message.date
		: (date ? date : base::unixtime::now()));
	const auto syntheticId = AyuArchive::syntheticMediaId(
		message.fakeId ? message.fakeId : message.messageId);

	auto postAuthor = !message.postAuthor.empty()
		? QString::fromStdString(message.postAuthor)
		: from
		? QString()
		: [&] {
			auto title = AyuArchive::getPeerTitle(
				message.userId,
				message.fromId);
			if (title.isEmpty() && message.fromId > 0) {
				title = AyuArchive::getPeerTitle(
					message.userId,
					-message.fromId);
			}
			return !title.isEmpty()
				? title
				: u"unknown user: %1"_q.arg(message.fromId);
		}();
	if (meta.isViewOnce) {
		AppendTag(postAuthor, tr::ayu_ArchiveViewOnceTag(tr::now));
	} else if (meta.ttlSeconds > 0) {
		AppendTag(
			postAuthor,
			tr::ayu_ArchiveSelfDestructTag(
				tr::now,
				lt_count,
				meta.ttlSeconds));
	}

	auto flags = MessageFlags(MessageFlag::AdminLogEntry);
	if (from) {
		flags |= MessageFlag::HasFromId;
	}
	if (!postAuthor.isEmpty()) {
		flags |= MessageFlag::HasPostAuthor;
	}

	if (meta.kind == AyuArchive::MediaKind::Photo) {
		const auto path = hasMediaFile
			? absMediaPath
			: (hasThumbFile ? absThumbPath : QString());
		if (const auto photo = CreateLocalPhotoFromPath(
				history,
				syntheticId,
				mediaDate,
				path)) {
			if (!hasMediaFile && hasThumbFile) {
				auto note = Ui::Text::Italic(
					tr::ayu_ArchivePreviewOnlyNote(tr::now));
				if (!textAndEntities.empty()) {
					textAndEntities.append(u"\n"_q);
				}
				textAndEntities.append(std::move(note));
			}
			return history->makeMessage(
				HistoryItemCommonFields{
					.id = history->nextNonHistoryEntryId(),
					.flags = flags,
					.from = from ? from->id : PeerId(),
					.date = date,
					.postAuthor = postAuthor,
				},
				photo,
				textAndEntities);
		}
	} else if (hasMediaFile) {
		const auto doc = CreateLocalDocumentFromPath(
			history,
			syntheticId,
			mediaDate,
			meta,
			absMediaPath,
			absThumbPath,
			hasThumbFile);
		return history->makeMessage(
			HistoryItemCommonFields{
				.id = history->nextNonHistoryEntryId(),
				.flags = flags,
				.from = from ? from->id : PeerId(),
				.date = date,
				.postAuthor = postAuthor,
			},
			doc,
			textAndEntities);
	} else if (hasThumbFile) {
		if (const auto photo = CreateLocalPhotoFromPath(
				history,
				syntheticId,
				mediaDate,
				absThumbPath)) {
			const auto label = FallbackLabelForMedia(meta);
			const auto noteText = label.isEmpty()
				? tr::ayu_ArchivePreviewOnlyNote(tr::now)
				: (label + u" · "_q + tr::ayu_ArchivePreviewOnlyNote(tr::now));
			if (!textAndEntities.empty()) {
				textAndEntities.append(u"\n"_q);
			}
			textAndEntities.append(Ui::Text::Italic(noteText));
			return history->makeMessage(
				HistoryItemCommonFields{
					.id = history->nextNonHistoryEntryId(),
					.flags = flags,
					.from = from ? from->id : PeerId(),
					.date = date,
					.postAuthor = postAuthor,
				},
				photo,
				textAndEntities);
		}
	}

	const auto fallback = FallbackLabelForMedia(meta);
	if (!fallback.isEmpty()) {
		if (textAndEntities.empty()) {
			textAndEntities = Ui::Text::Italic(fallback);
		} else {
			textAndEntities.append(u"\n"_q);
			textAndEntities.append(Ui::Text::Italic(fallback));
		}
	}
	return nullptr;
}

[[nodiscard]] PeerData *ResolveSenderPeer(
		not_null<Data::Session*> owner,
		ID fromId) {
	if (!fromId) {
		return nullptr;
	}
	const auto bare = uint64(std::abs(fromId));
	if (fromId < 0) {
		if (const auto channel = owner->channelLoaded(ChannelId(bare))) {
			return channel;
		}
		return owner->chatLoaded(ChatId(bare));
	}
	if (const auto user = owner->userLoaded(UserId(bare))) {
		return user;
	}
	if (const auto channel = owner->channelLoaded(ChannelId(bare))) {
		return channel;
	}
	return owner->chatLoaded(ChatId(bare));
}

[[nodiscard]] MessageFlags RestoredMessageFlags(int ayuFlags, bool hasFrom) {
	constexpr auto kMessageFlagOut = 0x00000002;
	constexpr auto kMessageFlagHasFromId = 0x00000100;
	constexpr auto kMessageFlagIsPost = 0x00004000;
	constexpr auto kMessageFlagHasPostAuthor = 0x00010000;
	constexpr auto kMessageFlagInvertMedia = 0x08000000;

	auto flags = MessageFlags();
	if (ayuFlags & kMessageFlagOut) {
		flags |= MessageFlag::Outgoing;
	}
	if (ayuFlags & kMessageFlagIsPost) {
		flags |= MessageFlag::Post;
	}
	if ((ayuFlags & kMessageFlagHasFromId) || hasFrom) {
		flags |= MessageFlag::HasFromId;
	}
	if (ayuFlags & kMessageFlagHasPostAuthor) {
		flags |= MessageFlag::HasPostAuthor;
	}
	if (ayuFlags & kMessageFlagInvertMedia) {
		flags |= MessageFlag::InvertMedia;
	}
	return flags;
}

[[nodiscard]] HistoryItem *BuildInlineDeletedItem(
		not_null<History*> history,
		const AyuMessageBase &record) {
	const auto owner = &history->owner();
	auto from = ResolveSenderPeer(owner, record.fromId);
	const auto msgDate = TimeId(record.date
		? record.date
		: (record.entityCreateDate
			? record.entityCreateDate
			: base::unixtime::now()));
	const auto meta = AyuArchive::DeserializeMediaMeta(
		record.documentSerialized);

	auto textAndEntities = tr::marked(QString::fromStdString(record.text));
	if (!record.textEntities.empty()) {
		const auto entities = AyuMapper::deserializeTextWithEntities(
			record.textEntities);
		textAndEntities.entities = Api::EntitiesFromMTP(
			&history->session(),
			entities.v);
	}

	auto postAuthor = QString::fromStdString(record.postAuthor);
	if (meta.isViewOnce) {
		AppendTag(postAuthor, tr::ayu_ArchiveViewOnceTag(tr::now));
	} else if (meta.ttlSeconds > 0) {
		AppendTag(
			postAuthor,
			tr::ayu_ArchiveSelfDestructTag(
				tr::now,
				lt_count,
				meta.ttlSeconds));
	}

	auto flags = RestoredMessageFlags(record.flags, from != nullptr);
	if ((flags & MessageFlag::Outgoing) && !from && history->peer->isUser()) {
		from = history->session().user();
		flags |= MessageFlag::HasFromId;
	}
	const auto isNonGeneralForumTopic = history->isForum()
		&& (record.topicId > 0)
		&& (MsgId(record.topicId) != Data::ForumTopic::kGeneralId);
	if (record.replyMessageId > 0 || isNonGeneralForumTopic) {
		flags |= MessageFlag::HasReplyInfo;
	}
	if (!postAuthor.isEmpty()) {
		flags |= MessageFlag::HasPostAuthor;
	}

	auto replyTo = FullReplyTo();
	if (record.replyMessageId > 0) {
		replyTo.messageId = FullMsgId(
			history->peer->id,
			MsgId(record.replyMessageId));
	}
	if (isNonGeneralForumTopic
		|| (record.replyMessageId > 0 && record.topicId > 0)) {
		replyTo.topicRootId = MsgId(record.topicId);
	}

	auto fields = HistoryItemCommonFields{
		.id = MsgId(record.messageId),
		.flags = flags,
		.from = from ? from->id : PeerId(),
		.replyTo = replyTo,
		.date = msgDate,
		.postAuthor = postAuthor,
		.groupedId = uint64(record.groupedId),
	};

	const auto absMediaPath = AyuArchive::absolutePath(
		QString::fromStdString(record.mediaPath));
	const auto absThumbPath = AyuArchive::absolutePath(
		QString::fromStdString(record.hqThumbPath));
	const auto hasMediaFile = !absMediaPath.isEmpty()
		&& QFileInfo::exists(absMediaPath)
		&& (QFileInfo(absMediaPath).size() > 0);
	const auto hasThumbFile = !absThumbPath.isEmpty()
		&& QFileInfo::exists(absThumbPath)
		&& (QFileInfo(absThumbPath).size() > 0);
	const auto syntheticId = AyuArchive::syntheticMediaId(
		record.fakeId ? record.fakeId : record.messageId);

	if (meta.kind == AyuArchive::MediaKind::Photo) {
		const auto path = hasMediaFile
			? absMediaPath
			: (hasThumbFile ? absThumbPath : QString());
		if (const auto photo = CreateLocalPhotoFromPath(
				history,
				syntheticId,
				msgDate,
				path)) {
			if (!hasMediaFile && hasThumbFile) {
				if (!textAndEntities.empty()) {
					textAndEntities.append(u"\n"_q);
				}
				textAndEntities.append(Ui::Text::Italic(
					tr::ayu_ArchivePreviewOnlyNote(tr::now)));
			}
			return history->makeMessage(
				std::move(fields),
				photo,
				textAndEntities);
		}
	} else if (meta.kind != AyuArchive::MediaKind::None && hasMediaFile) {
		const auto doc = CreateLocalDocumentFromPath(
			history,
			syntheticId,
			msgDate,
			meta,
			absMediaPath,
			absThumbPath,
			hasThumbFile);
		return history->makeMessage(
			std::move(fields),
			doc,
			textAndEntities);
	} else if (meta.kind != AyuArchive::MediaKind::None && hasThumbFile) {
		if (const auto photo = CreateLocalPhotoFromPath(
				history,
				syntheticId,
				msgDate,
				absThumbPath)) {
			const auto label = FallbackLabelForMedia(meta);
			const auto noteText = label.isEmpty()
				? tr::ayu_ArchivePreviewOnlyNote(tr::now)
				: (label + u" · "_q + tr::ayu_ArchivePreviewOnlyNote(tr::now));
			if (!textAndEntities.empty()) {
				textAndEntities.append(u"\n"_q);
			}
			textAndEntities.append(Ui::Text::Italic(noteText));
			return history->makeMessage(
				std::move(fields),
				photo,
				textAndEntities);
		}
	}

	if (meta.kind != AyuArchive::MediaKind::None) {
		const auto fallback = FallbackLabelForMedia(meta);
		if (!fallback.isEmpty()) {
			if (textAndEntities.empty()) {
				textAndEntities = Ui::Text::Italic(fallback);
			} else {
				textAndEntities.append(u"\n"_q);
				textAndEntities.append(Ui::Text::Italic(fallback));
			}
		}
	}
	if (textAndEntities.empty()) {
		textAndEntities = Ui::Text::Italic(tr::lng_message_empty(tr::now));
	}
	return history->makeMessage(
		std::move(fields),
		textAndEntities,
		MTP_messageMediaEmpty());
}

[[nodiscard]] HistoryItem *EnsureRestoredDeletedItem(
		not_null<History*> history,
		const AyuMessageBase &record) {
	const auto msgId = MsgId(record.messageId);
	auto item = history->owner().message(history->peer->id, msgId);
	if (item) {
		if (!item->isDeleted()) {
			return nullptr;
		}
		if (record.entityCreateDate > 0) {
			item->setDeletedAt(TimeId(record.entityCreateDate));
		}
		return item;
	}
	item = BuildInlineDeletedItem(history, record);
	if (!item) {
		return nullptr;
	}
	item->setDeleted();
	item->markDeletedAnimated();
	if (record.entityCreateDate > 0) {
		item->setDeletedAt(TimeId(record.entityCreateDate));
	}
	return item;
}

void injectArchivedMessagesIntoInitialSlice(
		not_null<History*> history,
		std::vector<MsgId> &messageIds,
		MsgRange range) {
	if (!AyuSettings::getInstance().saveDeletedMessages()
		|| range.from > range.till) {
		return;
	}
	const auto userId = ID(
		history->session().userId().bare & PeerId::kChatTypeMask);
	const auto dialogId = getDialogIdFromPeer(history->peer);
	if (!AyuArchive::mayHaveDeletedMessages(userId, dialogId)) {
		return;
	}

	auto liveIdsToHeal = std::vector<MsgId>();
	liveIdsToHeal.reserve(messageIds.size());
	for (const auto msgId : messageIds) {
		if (const auto live = history->owner().message(history->peer->id, msgId);
			live && live->isRegular() && !live->isDeleted()) {
			liveIdsToHeal.push_back(msgId);
		}
	}
	if (!liveIdsToHeal.empty()) {
		AyuArchive::removeFalseDeletedForLiveIds(
			userId,
			dialogId,
			liveIdsToHeal);
	}

	const auto minId = ID(std::max<int64>(1, int64(range.from.bare)));
	const auto maxId = (range.till == ServerMaxMsgId)
		? ID(0)
		: ID(range.till.bare);
	const auto archived = AyuArchive::getDeletedMessagesInRange(
		userId,
		dialogId,
		minId,
		maxId);
	if (archived.empty()) {
		return;
	}

	auto existing = base::flat_set<MsgId>(messageIds.begin(), messageIds.end());
	auto injected = 0;
	for (const auto &record : archived) {
		const auto msgId = MsgId(record.messageId);
		if (!IsServerMsgId(msgId)
			|| existing.contains(msgId)
			|| msgId < range.from
			|| msgId > range.till) {
			continue;
		}
		if (!EnsureRestoredDeletedItem(history, record)) {
			continue;
		}
		messageIds.push_back(msgId);
		existing.emplace(msgId);
		++injected;
	}
	if (injected > 0) {
		ranges::sort(messageIds);
	}
}

void injectArchivedMessagesIntoSlice(
		not_null<History*> history,
		const MTPmessages_Messages &result,
		MsgId messageId,
		Data::LoadDirection direction,
		std::vector<MsgId> &messageIds,
		MsgRange &noSkipRange,
		int &fullCount) {
	if (!AyuSettings::getInstance().saveDeletedMessages()
		|| result.type() == mtpc_messages_messagesNotModified) {
		return;
	}

	const auto rawMessages = result.match([](
			const MTPDmessages_messages &data) {
		return &data.vmessages().v;
	}, [](const MTPDmessages_messagesSlice &data) {
		return &data.vmessages().v;
	}, [](const MTPDmessages_channelMessages &data) {
		return &data.vmessages().v;
	}, [](const MTPDmessages_messagesNotModified &) {
		return static_cast<const QVector<MTPMessage>*>(nullptr);
	});
	if (!rawMessages) {
		return;
	}

	const auto allReturned = (result.type() == mtpc_messages_messages);
	const auto inexact = [&] {
		if (result.type() == mtpc_messages_messagesSlice) {
			return result.c_messages_messagesSlice().is_inexact();
		} else if (result.type() == mtpc_messages_channelMessages) {
			return result.c_messages_channelMessages().is_inexact();
		}
		return false;
	}();

	auto effectiveRange = noSkipRange;
	if (allReturned) {
		effectiveRange = MsgRange{ MsgId(0), ServerMaxMsgId };
	} else if (!inexact) {
		constexpr auto kHistoryLimit = 50;
		const auto rawCount = int(rawMessages->size());
		if (direction == Data::LoadDirection::Before) {
			if (rawCount < kHistoryLimit) {
				effectiveRange.from = MsgId(0);
			}
		} else if (direction == Data::LoadDirection::After) {
			if (rawCount < kHistoryLimit) {
				effectiveRange.till = ServerMaxMsgId;
			}
		} else {
			const auto pivot = MsgId(std::clamp(
				messageId.bare,
				int64(0),
				int64(0x3FFFFFFF)));
			if (pivot > 0) {
				const auto newerHalf = kHistoryLimit / 2;
				const auto olderHalf = kHistoryLimit - newerHalf;
				auto newerCount = 0;
				auto olderCount = 0;
				for (const auto &message : *rawMessages) {
					if (IdFromMessage(message) >= pivot) {
						++newerCount;
					} else {
						++olderCount;
					}
				}
				if (olderCount < olderHalf) {
					effectiveRange.from = MsgId(0);
				}
				if (newerCount < newerHalf) {
					effectiveRange.till = ServerMaxMsgId;
				}
			} else {
				effectiveRange.till = ServerMaxMsgId;
			}
		}
	}
	// Before(messageId) queries strictly < messageId; After(messageId) queries
	// strictly > messageId. Never re-query or promote the unqueried pivot ID.
	if (direction == Data::LoadDirection::Before && messageId > 0) {
		if (messageId.bare <= 1) {
			effectiveRange = MsgRange{ MsgId(1), MsgId(0) };
		} else {
			effectiveRange.till = std::min(
				effectiveRange.till,
				MsgId(messageId.bare - 1));
		}
	} else if (direction == Data::LoadDirection::After && messageId > 0) {
		if (messageId >= ServerMaxMsgId) {
			effectiveRange = MsgRange{ MsgId(1), MsgId(0) };
		} else {
			effectiveRange.from = std::max(
				effectiveRange.from,
				MsgId(messageId.bare + 1));
		}
	}

	const auto userId = ID(
		history->session().userId().bare & PeerId::kChatTypeMask);
	const auto dialogId = getDialogIdFromPeer(history->peer);

	auto liveIdsToHeal = messageIds;
	if (const auto last = history->lastServerMessage();
		last
		&& last->isRegular()
		&& !last->isDeleted()
		&& IsServerMsgId(last->id)) {
		liveIdsToHeal.push_back(last->id);
	}
	if (!liveIdsToHeal.empty()) {
		AyuArchive::removeFalseDeletedForLiveIds(
			userId,
			dialogId,
			liveIdsToHeal);
	}

	auto promoteRange = std::optional<MsgRange>();
	if (!inexact) {
		if (allReturned || rawMessages->empty()) {
			if (direction == Data::LoadDirection::Before) {
				if (messageId == 0) {
					promoteRange = MsgRange{ MsgId(1), ServerMaxMsgId };
				} else if (messageId.bare > 1) {
					promoteRange = MsgRange{
						MsgId(1),
						MsgId(messageId.bare - 1),
					};
				}
			} else if (direction == Data::LoadDirection::After) {
				if (messageId == 0) {
					promoteRange = MsgRange{ MsgId(1), ServerMaxMsgId };
				} else if (messageId < ServerMaxMsgId) {
					promoteRange = MsgRange{
						MsgId(messageId.bare + 1),
						ServerMaxMsgId,
					};
				}
			} else if (allReturned || fullCount == 0) {
				promoteRange = MsgRange{ MsgId(1), ServerMaxMsgId };
			}
		} else if (!messageIds.empty()) {
			const auto [minIt, maxIt] = std::minmax_element(
				messageIds.begin(),
				messageIds.end());
			if (*minIt < *maxIt) {
				promoteRange = MsgRange{ *minIt, *maxIt };
			}
		}
	}
	if (promoteRange && promoteRange->from <= promoteRange->till) {
		const auto promoteMinId = ID(
			std::max<int64>(1, int64(promoteRange->from.bare)));
		const auto promoteMaxId = (promoteRange->till == ServerMaxMsgId)
			? ID(0)
			: ID(promoteRange->till.bare);
		AyuArchive::promoteMissingCachedInRange(
			&history->session(),
			history->peer->id,
			dialogId,
			promoteMinId,
			promoteMaxId,
			messageIds);
	}

	const auto archived = (effectiveRange.from <= effectiveRange.till)
		? AyuArchive::getDeletedMessagesInRange(
			userId,
			dialogId,
			ID(std::max<int64>(1, int64(effectiveRange.from.bare))),
			(effectiveRange.till == ServerMaxMsgId)
				? ID(0)
				: ID(effectiveRange.till.bare))
		: std::vector<AyuMessageBase>();

	auto injected = 0;
	if (!archived.empty()) {
		auto existing = base::flat_set<MsgId>(
			messageIds.begin(),
			messageIds.end());
		auto minInjected = MsgId(0);
		auto maxInjected = MsgId(0);
		for (const auto &record : archived) {
			const auto msgId = MsgId(record.messageId);
			if (!IsServerMsgId(msgId)
				|| existing.contains(msgId)
				|| msgId < effectiveRange.from
				|| msgId > effectiveRange.till) {
				continue;
			}
			if (!EnsureRestoredDeletedItem(history, record)) {
				continue;
			}
			messageIds.push_back(msgId);
			existing.emplace(msgId);
			if (!minInjected || msgId < minInjected) {
				minInjected = msgId;
			}
			if (!maxInjected || msgId > maxInjected) {
				maxInjected = msgId;
			}
			++injected;
		}
		if (injected > 0) {
			ranges::sort(messageIds);
			if (effectiveRange.from == MsgId(0)) {
				noSkipRange.from = MsgId(0);
			} else if (minInjected) {
				accumulate_min(noSkipRange.from, minInjected);
			}
			if (effectiveRange.till == ServerMaxMsgId) {
				noSkipRange.till = ServerMaxMsgId;
			} else if (maxInjected) {
				accumulate_max(noSkipRange.till, maxInjected);
			}
		}
	}

	if (allReturned) {
		if (injected > 0) {
			fullCount = std::max(fullCount, int(messageIds.size()));
		}
	} else {
		const auto totalArchived = AyuArchive::countDeletedMessages(
			userId,
			dialogId);
		if (totalArchived > 0) {
			fullCount = int(std::min<int64>(
				int64(fullCount) + totalArchived,
				std::numeric_limits<int>::max()));
		}
	}
}

int injectArchivedMessagesIntoDescendingList(
		not_null<History*> history,
		std::vector<MsgId> &list,
		ID minMsgId,
		ID maxMsgId,
		ID topicId,
		ID sublistPeerId) {
	if (!AyuSettings::getInstance().saveDeletedMessages()) {
		return 0;
	}
	const auto userId = ID(
		history->session().userId().bare & PeerId::kChatTypeMask);
	const auto dialogId = getDialogIdFromPeer(history->peer);
	const auto minId = std::max<ID>(1, minMsgId);
	const auto archived = AyuArchive::getDeletedMessagesInRange(
		userId,
		dialogId,
		minId,
		maxMsgId,
		topicId,
		sublistPeerId);
	if (archived.empty()) {
		return 0;
	}

	auto existing = base::flat_set<MsgId>(list.begin(), list.end());
	auto injected = 0;
	for (const auto &record : archived) {
		const auto msgId = MsgId(record.messageId);
		if (!IsServerMsgId(msgId)
			|| existing.contains(msgId)
			|| msgId.bare < minId
			|| (maxMsgId > 0 && msgId.bare > maxMsgId)) {
			continue;
		}
		if (!EnsureRestoredDeletedItem(history, record)) {
			continue;
		}
		list.push_back(msgId);
		existing.emplace(msgId);
		++injected;
	}
	if (injected > 0) {
		ranges::sort(list, std::greater<>());
	}
	return injected;
}

bool hasRestorableExpiredMedia(not_null<HistoryItem*> item) {
	if (!AyuSettings::getInstance().saveDeletedMessages()) {
		return false;
	}
	const auto userId = ID(
		item->history()->session().userId().bare & PeerId::kChatTypeMask);
	const auto dialogId = getDialogIdFromPeer(item->history()->peer);
	const auto record = AyuArchive::getArchivedMessage(
		userId,
		dialogId,
		item->id.bare);
	if (!record) {
		return false;
	}
	const auto meta = AyuArchive::DeserializeMediaMeta(
		record->documentSerialized);
	if (meta.kind == AyuArchive::MediaKind::None) {
		return false;
	}
	const auto absMediaPath = AyuArchive::absolutePath(
		QString::fromStdString(record->mediaPath));
	const auto absThumbPath = AyuArchive::absolutePath(
		QString::fromStdString(record->hqThumbPath));
	const auto hasMedia = !absMediaPath.isEmpty()
		&& QFileInfo::exists(absMediaPath)
		&& (QFileInfo(absMediaPath).size() > 0);
	const auto hasThumb = !absThumbPath.isEmpty()
		&& QFileInfo::exists(absThumbPath)
		&& (QFileInfo(absThumbPath).size() > 0);
	return hasMedia || hasThumb;
}

void restoreExpiredMedia(
		not_null<HistoryItem*> item,
		const MTPDmessage &data) {
	const auto history = item->history();
	const auto userId = ID(
		history->session().userId().bare & PeerId::kChatTypeMask);
	const auto dialogId = getDialogIdFromPeer(history->peer);
	const auto record = AyuArchive::getArchivedMessage(
		userId,
		dialogId,
		item->id.bare);
	if (!record) {
		return;
	}
	const auto meta = AyuArchive::DeserializeMediaMeta(
		record->documentSerialized);
	if (meta.kind == AyuArchive::MediaKind::None) {
		return;
	}
	const auto absMediaPath = AyuArchive::absolutePath(
		QString::fromStdString(record->mediaPath));
	const auto absThumbPath = AyuArchive::absolutePath(
		QString::fromStdString(record->hqThumbPath));
	const auto hasMediaFile = !absMediaPath.isEmpty()
		&& QFileInfo::exists(absMediaPath)
		&& (QFileInfo(absMediaPath).size() > 0);
	const auto hasThumbFile = !absThumbPath.isEmpty()
		&& QFileInfo::exists(absThumbPath)
		&& (QFileInfo(absThumbPath).size() > 0);
	const auto mediaDate = TimeId(record->date
		? record->date
		: (data.vdate().v ? data.vdate().v : base::unixtime::now()));
	const auto syntheticId = AyuArchive::syntheticMediaId(
		record->fakeId ? record->fakeId : record->messageId);

	auto caption = TextWithEntities{
		qs(data.vmessage()),
		Api::EntitiesFromMTP(
			&history->session(),
			data.ventities().value_or_empty()),
	};
	if (caption.empty() && !record->text.empty()) {
		caption = tr::marked(QString::fromStdString(record->text));
		if (!record->textEntities.empty()) {
			const auto entities = AyuMapper::deserializeTextWithEntities(
				record->textEntities);
			caption.entities = Api::EntitiesFromMTP(
				&history->session(),
				entities.v);
		}
	}

	auto hint = QString();
	if (meta.isViewOnce) {
		hint = tr::ayu_ArchiveViewOnceTag(tr::now);
	} else if (meta.ttlSeconds > 0) {
		hint = tr::ayu_ArchiveSelfDestructTag(
			tr::now,
			lt_count,
			meta.ttlSeconds);
	}

	if (meta.kind == AyuArchive::MediaKind::Photo) {
		const auto path = hasMediaFile
			? absMediaPath
			: (hasThumbFile ? absThumbPath : QString());
		if (const auto photo = CreateLocalPhotoFromPath(
				history,
				syntheticId,
				mediaDate,
				path)) {
			if (!hasMediaFile && hasThumbFile) {
				if (!caption.empty()) {
					caption.append(u"\n"_q);
				}
				caption.append(Ui::Text::Italic(
					tr::ayu_ArchivePreviewOnlyNote(tr::now)));
			}
			item->applyArchivedMedia(
				std::make_unique<Data::MediaPhoto>(
					item,
					photo,
					Data::MediaPhoto::Args()),
				caption,
				hint);
			return;
		}
	} else if (hasMediaFile) {
		const auto doc = CreateLocalDocumentFromPath(
			history,
			syntheticId,
			mediaDate,
			meta,
			absMediaPath,
			absThumbPath,
			hasThumbFile);
		item->applyArchivedMedia(
			std::make_unique<Data::MediaFile>(
				item,
				doc,
				Data::MediaFile::Args{
					.skipPremiumEffect = !history->session().premium(),
				}),
			caption,
			hint);
		return;
	} else if (hasThumbFile) {
		if (const auto photo = CreateLocalPhotoFromPath(
				history,
				syntheticId,
				mediaDate,
				absThumbPath)) {
			const auto label = FallbackLabelForMedia(meta);
			const auto noteText = label.isEmpty()
				? tr::ayu_ArchivePreviewOnlyNote(tr::now)
				: (label + u" · "_q + tr::ayu_ArchivePreviewOnlyNote(tr::now));
			if (!caption.empty()) {
				caption.append(u"\n"_q);
			}
			caption.append(Ui::Text::Italic(noteText));
			item->applyArchivedMedia(
				std::make_unique<Data::MediaPhoto>(
					item,
					photo,
					Data::MediaPhoto::Args()),
				caption,
				hint);
			return;
		}
	}
	const auto fallback = FallbackLabelForMedia(meta);
	if (!fallback.isEmpty()) {
		if (caption.empty()) {
			caption = Ui::Text::Italic(fallback);
		} else {
			caption.append(u"\n"_q);
			caption.append(Ui::Text::Italic(fallback));
		}
	} else if (caption.empty()) {
		caption = Ui::Text::Italic(tr::lng_message_empty(tr::now));
	}
	item->applyArchivedMedia(nullptr, caption, hint);
}

namespace {

[[nodiscard]] bool IsDiffNewlineGrapheme(
		const QString &text,
		int start,
		int end) {
	return (text[start] == QChar('\n'))
		|| ((end - start == 2)
			&& (text[start] == QChar('\r'))
			&& (text[start + 1] == QChar('\n')));
}

[[nodiscard]] bool IsDiffWordGrapheme(
		const QString &text,
		int start,
		int end) {
	if (start >= end) {
		return false;
	}
	const auto first = text[start];
	auto ucs4 = uint(first.unicode());
	if (first.isHighSurrogate()
		&& (start + 1 < end)
		&& text[start + 1].isLowSurrogate()) {
		ucs4 = QChar::surrogateToUcs4(ucs4, text[start + 1].unicode());
	}
	if (!QChar::isLetterOrNumber(ucs4) && ucs4 != uint('_')) {
		return false;
	}
	for (auto i = start + 1; i < end; ++i) {
		if (text[i] == QChar(0xFE0F) || text[i] == QChar(0x20E3)) {
			return false;
		}
	}
	return true;
}

[[nodiscard]] bool IsDiffApostrophe(QChar ch) {
	return ch == QChar('\'') || ch == QChar(0x2019);
}

[[nodiscard]] std::vector<QString> TokenizeForDiff(const QString &text) {
	auto tokens = std::vector<QString>();
	const auto len = int(text.size());
	if (len == 0) {
		return tokens;
	}
	auto boundaries = std::vector<int>();
	boundaries.push_back(0);
	auto finder = QTextBoundaryFinder(QTextBoundaryFinder::Grapheme, text);
	for (auto next = finder.toNextBoundary()
		; next > 0
		; next = finder.toNextBoundary()) {
		boundaries.push_back(int(next));
	}
	if (boundaries.back() < len) {
		boundaries.push_back(len);
	}
	const auto count = int(boundaries.size()) - 1;
	for (auto i = 0; i < count;) {
		const auto start = boundaries[i];
		const auto end = boundaries[i + 1];
		if (IsDiffNewlineGrapheme(text, start, end)) {
			tokens.push_back(text.mid(start, end - start));
			++i;
		} else if (text[start].isSpace()) {
			const auto runStart = start;
			++i;
			while (i < count) {
				const auto s = boundaries[i];
				const auto e = boundaries[i + 1];
				if (IsDiffNewlineGrapheme(text, s, e) || !text[s].isSpace()) {
					break;
				}
				++i;
			}
			tokens.push_back(text.mid(runStart, boundaries[i] - runStart));
		} else if (IsDiffWordGrapheme(text, start, end)) {
			const auto runStart = start;
			++i;
			while (i < count) {
				const auto s = boundaries[i];
				const auto e = boundaries[i + 1];
				if (IsDiffWordGrapheme(text, s, e)) {
					++i;
				} else if ((e - s == 1)
					&& IsDiffApostrophe(text[s])
					&& (i + 1 < count)
					&& IsDiffWordGrapheme(
						text,
						boundaries[i + 1],
						boundaries[i + 2])) {
					++i;
				} else {
					break;
				}
			}
			tokens.push_back(text.mid(runStart, boundaries[i] - runStart));
		} else {
			tokens.push_back(text.mid(start, end - start));
			++i;
		}
	}
	return tokens;
}

struct DiffTrimmedRun {
	QString leading;
	QString core;
	QString trailing;
};

[[nodiscard]] DiffTrimmedRun SplitTrimmedWhitespace(const QString &text) {
	auto left = 0;
	auto right = int(text.size());
	while (left < right && text[left].isSpace()) {
		++left;
	}
	while (right > left && text[right - 1].isSpace()) {
		--right;
	}
	return {
		.leading = text.left(left),
		.core = text.mid(left, right - left),
		.trailing = text.mid(right),
	};
}

void AppendInlineHunk(
		TextWithEntities &out,
		const QString &removed,
		const QString &added) {
	const auto r = SplitTrimmedWhitespace(removed);
	const auto a = SplitTrimmedWhitespace(added);
	const auto lead = a.leading.isEmpty() ? r.leading : a.leading;
	const auto trail = a.trailing.isEmpty() ? r.trailing : a.trailing;
	if (!lead.isEmpty()) {
		out.append(lead);
	}
	if (!r.core.isEmpty() && !a.core.isEmpty()) {
		out.append(Ui::Text::StrikeOut(r.core));
		out.append(u" → "_q);
		out.append(Ui::Text::Bold(a.core));
	} else if (!r.core.isEmpty()) {
		out.append(Ui::Text::StrikeOut(r.core));
	} else if (!a.core.isEmpty()) {
		out.append(Ui::Text::Bold(a.core));
	}
	if (!trail.isEmpty()) {
		out.append(trail);
	}
}

void AppendStyledSegment(
		TextWithEntities &out,
		const QString &text,
		bool isRemoved) {
	if (text.isEmpty()) {
		return;
	}
	auto pos = 0;
	const auto len = int(text.size());
	while (pos < len) {
		const auto nl = text.indexOf(QChar('\n'), pos);
		const auto end = (nl < 0) ? len : nl;
		if (end > pos) {
			const auto parts = SplitTrimmedWhitespace(text.mid(pos, end - pos));
			if (!parts.leading.isEmpty()) {
				out.append(parts.leading);
			}
			if (!parts.core.isEmpty()) {
				out.append(isRemoved
					? Ui::Text::StrikeOut(parts.core)
					: Ui::Text::Bold(parts.core));
			}
			if (!parts.trailing.isEmpty()) {
				out.append(parts.trailing);
			}
		}
		if (nl >= 0) {
			out.append(u"\n"_q);
			pos = nl + 1;
		} else {
			break;
		}
	}
}

[[nodiscard]] TextWithEntities BuildHighlightedSide(
		const std::vector<QString> &tokens,
		const std::vector<bool> &mask,
		bool isRemoved) {
	auto out = TextWithEntities();
	auto pending = QString();
	for (auto i = size_t(0); i < tokens.size(); ++i) {
		if (mask[i]) {
			pending.append(tokens[i]);
		} else {
			if (!pending.isEmpty()) {
				AppendStyledSegment(out, pending, isRemoved);
				pending.clear();
			}
			out.append(tokens[i]);
		}
	}
	if (!pending.isEmpty()) {
		AppendStyledSegment(out, pending, isRemoved);
	}
	return out;
}

} // namespace

TextWithEntities buildEditDiffText(
		const TextWithEntities &oldText,
		const std::optional<QString> &newerText) {
	constexpr auto kMaxDiffTokens = 500;
	constexpr auto kInlineMaxLength = 160;
	constexpr auto kInlineMinOverlapPct = 35;
	constexpr auto kBeforeAfterMinOverlapPct = 25;
	if (!newerText.has_value() || oldText.text == *newerText) {
		return oldText;
	}
	const auto &targetText = *newerText;
	if (targetText.isEmpty()) {
		auto result = tr::marked();
		AppendStyledSegment(result, oldText.text, true);
		return result;
	}
	if (oldText.text.isEmpty()) {
		auto result = Ui::Text::Italic(
			tr::ayu_EditDiffAfter(tr::now) + u":"_q);
		result.append(u"\n"_q);
		AppendStyledSegment(result, targetText, false);
		return result;
	}

	const auto a = TokenizeForDiff(oldText.text);
	const auto b = TokenizeForDiff(targetText);
	const auto n = int(a.size());
	const auto m = int(b.size());
	const auto lcsSkipped = (n == 0
		|| m == 0
		|| n > kMaxDiffTokens
		|| m > kMaxDiffTokens);

	auto dp = std::vector<int>();
	auto removedMask = std::vector<bool>();
	auto addedMask = std::vector<bool>();
	auto matchedChars = int64(0);
	auto hunkCount = 0;

	if (!lcsSkipped) {
		const auto cols = m + 1;
		dp.assign((n + 1) * cols, 0);
		for (auto i = n - 1; i >= 0; --i) {
			for (auto j = m - 1; j >= 0; --j) {
				if (a[i] == b[j]) {
					dp[i * cols + j] = dp[(i + 1) * cols + (j + 1)] + 1;
				} else {
					dp[i * cols + j] = std::max(
						dp[(i + 1) * cols + j],
						dp[i * cols + (j + 1)]);
				}
			}
		}

		removedMask.assign(size_t(n), false);
		addedMask.assign(size_t(m), false);
		auto i = 0;
		auto j = 0;
		auto inHunk = false;
		while (i < n && j < m) {
			if (a[i] == b[j]) {
				matchedChars += a[i].size();
				inHunk = false;
				++i;
				++j;
			} else {
				if (!inHunk) {
					++hunkCount;
					inHunk = true;
				}
				if (dp[(i + 1) * cols + j] >= dp[i * cols + (j + 1)]) {
					removedMask[size_t(i)] = true;
					++i;
				} else {
					addedMask[size_t(j)] = true;
					++j;
				}
			}
		}
		if (i < n || j < m) {
			if (!inHunk) {
				++hunkCount;
			}
			while (i < n) {
				removedMask[size_t(i)] = true;
				++i;
			}
			while (j < m) {
				addedMask[size_t(j)] = true;
				++j;
			}
		}
	}

	const auto maxLen = std::max(oldText.text.size(), targetText.size());
	const auto overlapPct = (maxLen > 0)
		? int((matchedChars * 100) / maxLen)
		: 0;

	const auto useInline = !lcsSkipped
		&& !oldText.text.contains(QChar('\n'))
		&& !targetText.contains(QChar('\n'))
		&& oldText.text.size() <= kInlineMaxLength
		&& targetText.size() <= kInlineMaxLength
		&& hunkCount >= 1
		&& hunkCount <= 2
		&& overlapPct >= kInlineMinOverlapPct;

	if (useInline) {
		const auto cols = m + 1;
		auto result = TextWithEntities();
		auto pendingRemoved = QString();
		auto pendingAdded = QString();
		const auto flush = [&] {
			if (!pendingRemoved.isEmpty() || !pendingAdded.isEmpty()) {
				AppendInlineHunk(result, pendingRemoved, pendingAdded);
				pendingRemoved.clear();
				pendingAdded.clear();
			}
		};
		auto i = 0;
		auto j = 0;
		while (i < n && j < m) {
			if (a[i] == b[j]) {
				flush();
				result.append(a[i]);
				++i;
				++j;
			} else if (dp[(i + 1) * cols + j] >= dp[i * cols + (j + 1)]) {
				pendingRemoved.append(a[i]);
				++i;
			} else {
				pendingAdded.append(b[j]);
				++j;
			}
		}
		while (i < n) {
			pendingRemoved.append(a[i]);
			++i;
		}
		while (j < m) {
			pendingAdded.append(b[j]);
			++j;
		}
		flush();
		return result;
	}

	auto before = TextWithEntities();
	auto after = TextWithEntities();
	if (!lcsSkipped && overlapPct >= kBeforeAfterMinOverlapPct) {
		before = BuildHighlightedSide(a, removedMask, true);
		after = BuildHighlightedSide(b, addedMask, false);
	} else {
		before = oldText;
		after = tr::marked(targetText);
	}

	auto result = Ui::Text::Italic(tr::ayu_EditDiffBefore(tr::now) + u":"_q);
	result.append(u"\n"_q);
	result.append(std::move(before));
	result.append(u"\n\n"_q);
	result.append(Ui::Text::Italic(tr::ayu_EditDiffAfter(tr::now) + u":"_q));
	result.append(u"\n"_q);
	result.append(std::move(after));
	return result;
}

} // namespace AyuArchiveMedia
