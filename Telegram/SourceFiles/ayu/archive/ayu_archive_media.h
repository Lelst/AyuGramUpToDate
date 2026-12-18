// This is the source code of AyuGram for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2026
#pragma once

#include "ayu/data/entities.h"

class History;
class HistoryItem;
class PeerData;
struct TextWithEntities;

namespace AyuArchiveMedia {

void captureItemMedia(
	ID recordId,
	uint64 generation,
	not_null<HistoryItem*> item,
	bool forceCloudDownload);

void cancelForDialog(ID userId, ID dialogId);
void cancelAll();

[[nodiscard]] HistoryItem *buildArchivedHistoryItem(
	not_null<History*> history,
	const AyuMessageBase &message,
	PeerData *from,
	TimeId date,
	TextWithEntities &textAndEntities);

} // namespace AyuArchiveMedia
