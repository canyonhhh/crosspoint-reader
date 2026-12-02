#include <Arduino.h>
#include <CrossPointPosition.h>
#include <Epub.h>
#include <HalStorage.h>
#include <KOReaderCredentialStore.h>
#include <Logging.h>
#include <ProgressMapper.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

#include "SyncEngine.h"

namespace {
// One book per line, oldest first: its path, then a tab and its failed attempts when there are any.
constexpr char QUEUE_FILE[] = "/.crosspoint/sync_on_sleep.txt";
constexpr char QUEUE_BACKUP[] = "/.crosspoint/sync_on_sleep.txt.bak";  // left by an interrupted writeFile
// Bound the file and the time one sleep spends uploading.
constexpr size_t MAX_QUEUED_BOOKS = 16;
constexpr size_t MAX_QUEUE_FILE_BYTES = 8 * 1024;
constexpr unsigned long PUSH_BUDGET_MS = 60 * 1000;
// A book the server keeps refusing is dropped after this many sleeps.
constexpr uint8_t MAX_FAILED_ATTEMPTS = 5;

struct QueuedBook {
  std::string path;
  uint8_t failures = 0;
};

bool queueExists() { return Storage.exists(QUEUE_FILE) || Storage.exists(QUEUE_BACKUP); }

// False when the queue exists but cannot be read; callers then leave it untouched.
bool loadQueue(std::vector<QueuedBook>& books) {
  books.clear();
  if (!queueExists()) return true;
  // readFile falls back to the backup that an interrupted write leaves.
  const String text = Storage.readFile(QUEUE_FILE);
  if (text.isEmpty()) {
    LOG_ERR("SYNC", "Could not read the sleep queue");
    return false;
  }
  books.reserve(MAX_QUEUED_BOOKS + 1);
  const char* line = text.c_str();
  while (*line && books.size() < MAX_QUEUED_BOOKS) {
    const char* end = std::strchr(line, '\n');
    if (!end) end = line + std::strlen(line);
    const char* tab = static_cast<const char*>(std::memchr(line, '\t', end - line));
    const char* pathEnd = tab ? tab : end;
    if (pathEnd > line) {
      QueuedBook book;
      book.path.assign(line, pathEnd);
      if (tab) book.failures = static_cast<uint8_t>(std::min<unsigned long>(std::strtoul(tab + 1, nullptr, 10), 255));
      books.push_back(std::move(book));
    }
    line = *end ? end + 1 : end;
  }
  return true;
}

void saveQueue(std::vector<QueuedBook>& books) {
  size_t size = 0;
  for (const QueuedBook& book : books) size += book.path.size() + 5;  // tab, up to 3 digits, newline
  while (size > MAX_QUEUE_FILE_BYTES) {
    LOG_ERR("SYNC", "Sync on sleep queue too large; dropping %s", books.front().path.c_str());
    size -= books.front().path.size() + 5;
    books.erase(books.begin());
  }
  if (books.empty()) {
    if (Storage.exists(QUEUE_FILE) && !Storage.remove(QUEUE_FILE)) LOG_ERR("SYNC", "Could not clear the sleep queue");
    if (Storage.exists(QUEUE_BACKUP)) Storage.remove(QUEUE_BACKUP);
    return;
  }
  // At most MAX_QUEUE_FILE_BYTES. writeFile replaces the file through a temporary file.
  String text;
  if (!text.reserve(size)) {
    LOG_ERR("SYNC", "OOM: sleep queue (%u bytes)", static_cast<unsigned>(size));
    return;
  }
  for (const QueuedBook& book : books) {
    text += book.path.c_str();
    if (book.failures > 0) {
      text += '\t';
      text += static_cast<unsigned>(book.failures);
    }
    text += '\n';
  }
  if (!Storage.writeFile(QUEUE_FILE, text)) LOG_ERR("SYNC", "Could not write the sleep queue");
}

// The book's saved reading position, as the reader writes it to progress.bin.
bool loadSavedPosition(const std::string& progressPath, CrossPointPosition& position) {
  uint8_t data[10];
  HalFile file;
  if (!Storage.openFileForRead("SYNC", progressPath, file)) return false;
  const int size = file.read(data, sizeof(data));
  if (size != 4 && size != 6 && size != 10) return false;
  position = {data[0] | (data[1] << 8), data[2] | (data[3] << 8), size >= 6 ? data[4] | (data[5] << 8) : 0};
  if (position.pageNumber == UINT16_MAX) position.pageNumber = 0;  // stale last-page sentinel
  position.hasResolvedSpineIndex = true;
  position.hasMappedPage = true;
  if (size == 10) {
    position.visibleTextOffset = static_cast<uint32_t>(data[6]) | (static_cast<uint32_t>(data[7]) << 8) |
                                 (static_cast<uint32_t>(data[8]) << 16) | (static_cast<uint32_t>(data[9]) << 24);
    position.hasVisibleTextOffset = true;
  }
  return true;
}

enum class PushResult {
  Uploaded,
  Dropped,  // nothing left to upload: the book, its cache, or its saved position is gone
  Retry,    // this book failed; count the attempt and try the next one
  Stop,     // the network, server, account, or heap failed; keep the rest for a later sleep
};

PushResult pushBook(const std::string& bookPath) {
  if (!Storage.exists(bookPath.c_str())) {
    LOG_INF("SYNC", "Sync on sleep: %s is gone; dropped", bookPath.c_str());
    return PushResult::Dropped;
  }
  // Metadata only, as the manual sync does: no CSS, and no cache rebuild when it is missing.
  auto epub = std::make_shared<Epub>(bookPath, "/.crosspoint");
  const std::string progressPath = epub->getCachePath() + "/progress.bin";
  if (!Storage.exists(progressPath.c_str())) {
    LOG_INF("SYNC", "Sync on sleep: no saved position for %s; dropped", bookPath.c_str());
    return PushResult::Dropped;
  }
  CrossPointPosition position{};
  if (!loadSavedPosition(progressPath, position)) {
    LOG_ERR("SYNC", "Sync on sleep: could not read the position of %s", bookPath.c_str());
    return PushResult::Retry;
  }
  if (!Storage.exists((epub->getCachePath() + "/book.bin").c_str())) {
    LOG_INF("SYNC", "Sync on sleep: %s has no cache; dropped", bookPath.c_str());
    return PushResult::Dropped;
  }
  epub->setupCacheDir();
  if (!epub->load(false, true) || epub->getSpineItemsCount() <= 0) {
    LOG_ERR("SYNC", "Sync on sleep: could not load %s", bookPath.c_str());
    return PushResult::Retry;
  }
  // The last page and the finished screen both mean the book was read to its end: upload the
  // end of the last chapter. A one-page chapter would otherwise map to its start.
  const int lastSpine = epub->getSpineItemsCount() - 1;
  if (position.spineIndex > lastSpine ||
      (position.spineIndex == lastSpine && position.totalPages > 0 && position.pageNumber >= position.totalPages - 1)) {
    position = {lastSpine, 1, 2};
    position.hasResolvedSpineIndex = true;
  }
  KOReaderProgress progress =
      syncEngine::localProgress("", bookPath, epub.get(), position, ProgressMapper::toSavedProgress(epub, position));
  epub.reset();  // free the book before the network needs the heap

  progress.document = syncEngine::documentId(bookPath);
  if (progress.document.empty()) {
    LOG_ERR("SYNC", "Sync on sleep: no document id for %s", bookPath.c_str());
    return PushResult::Retry;
  }
  // Clippings wait for the book's next sync; the position is still uploaded.
  if (!syncEngine::syncExtensions(bookPath, progress.document)) {
    LOG_ERR("SYNC", "Sync on sleep: clippings failed for %s", bookPath.c_str());
  }
  const KOReaderSyncClient::Error result = syncEngine::push(progress);
  LOG_INF("SYNC", "Sync on sleep: %s at %.4f, upload result=%d", bookPath.c_str(), progress.percentage, result);
  switch (result) {
    case KOReaderSyncClient::OK:
      return PushResult::Uploaded;
    case KOReaderSyncClient::NO_CREDENTIALS:
    case KOReaderSyncClient::NETWORK_ERROR:
    case KOReaderSyncClient::AUTH_FAILED:
    case KOReaderSyncClient::LOW_MEMORY:
      return PushResult::Stop;
    default:
      // A 5xx means the server is down, not that it refuses this book.
      return KOReaderSyncClient::lastHttpCode >= 500 ? PushResult::Stop : PushResult::Retry;
  }
}
}  // namespace

KOReaderProgress syncEngine::localProgress(const std::string& documentHash, const std::string& bookPath, Epub* epub,
                                           const CrossPointPosition& position, const SavedProgressPosition& saved) {
  KOReaderProgress progress;
  progress.document = documentHash;
  progress.progress = saved.xpath;
  progress.percentage = saved.percentage;

  // Rich position for server profiles that explicitly support the CrossPoint extension.
  // The HTTP client enforces the same boundary before serializing the extension.
  if (KOREADER_STORE.supportsRichProgress()) {
    KOReaderRichPosition pos;
    const float pct = saved.percentage < 0.0f ? 0.0f : saved.percentage > 1.0f ? 1.0f : saved.percentage;
    pos.pctQ = static_cast<uint32_t>(pct * 1000000.0f + 0.5f);
    pos.spineIndex = static_cast<uint16_t>(position.spineIndex);
    pos.pageNumber = static_cast<uint16_t>(position.pageNumber);
    pos.totalPages = static_cast<uint16_t>(position.totalPages > 0 ? position.totalPages : 1);
    if (position.hasParagraphIndex) {
      pos.paragraphIndex = position.paragraphIndex;
    }
    pos.xpath = saved.xpath;
    progress.position = std::move(pos);
  }

  // Optionally include document metadata (KOReader PR #15306)
  if (KOREADER_STORE.getSendMetadata()) {
    KOReaderMetadata meta;
    const auto lastSlash = bookPath.rfind('/');
    meta.filename = (lastSlash != std::string::npos) ? bookPath.substr(lastSlash + 1) : bookPath;
    if (epub) {
      meta.title = epub->getTitle();
      meta.authors = epub->getAuthor();
      if (KOREADER_STORE.supportsExtendedMetadata()) {
        Epub::SyncMetadata syncMetadata;
        if (epub->loadSyncMetadata(syncMetadata)) {
          meta.isbn = std::move(syncMetadata.isbn);
          meta.asin = std::move(syncMetadata.asin);
          meta.series = std::move(syncMetadata.series);
          meta.seriesIndex = syncMetadata.seriesIndex;
        } else {
          LOG_DBG("SYNC", "Could not read extended EPUB metadata; sending core metadata only");
        }
      }
    } else {
      LOG_ERR("SYNC", "Epub unavailable for metadata; sending filename only");
    }
    // Plugin sidecar fields ("<book>.meta.json", written at download time via
    // the catalog sidecar mechanism or /api/plugin-fs) ride along so a custom
    // sync server can route progress by a service book id.
    // A missing sidecar (the common case) leaves extraJson empty.
    Storage.readFileToString("SYNC", bookPath + ".meta.json", 2 * 1024, meta.extraJson);
    progress.metadata = std::move(meta);
  }
  return progress;
}

void syncEngine::queueSleepPush(const std::string& bookPath) {
  if (!KOREADER_STORE.getSyncOnSleep() || !KOREADER_STORE.hasCredentials()) return;
  std::vector<QueuedBook> books;
  if (!loadQueue(books)) return;
  const auto it =
      std::find_if(books.begin(), books.end(), [&](const QueuedBook& book) { return book.path == bookPath; });
  if (it != books.end()) {
    if (it->failures == 0) return;
    it->failures = 0;  // a new position deserves new attempts
  } else {
    if (books.size() >= MAX_QUEUED_BOOKS) {
      LOG_ERR("SYNC", "Sync on sleep queue full; dropping %s", books.front().path.c_str());
      books.erase(books.begin());
    }
    books.push_back({bookPath, 0});
  }
  saveQueue(books);
}

void syncEngine::sleepBookMoved(const std::string& from, const std::string& to) {
  std::vector<QueuedBook> books;
  if (!loadQueue(books)) return;
  const auto it = std::find_if(books.begin(), books.end(), [&](const QueuedBook& book) { return book.path == from; });
  if (it == books.end()) return;
  it->path = to;
  saveQueue(books);
}

bool syncEngine::sleepPushPending() {
  if (!queueExists()) return false;
  if (KOREADER_STORE.getSyncOnSleep() && KOREADER_STORE.hasCredentials()) return true;
  LOG_INF("SYNC", "Sync on sleep is off; discarding the queue");
  Storage.remove(QUEUE_FILE);
  Storage.remove(QUEUE_BACKUP);
  return false;
}

void syncEngine::pushQueuedProgress() {
  std::vector<QueuedBook> books;
  if (!loadQueue(books)) return;
  LOG_INF("SYNC", "Sync on sleep: uploading %u book(s)", static_cast<unsigned>(books.size()));
  const unsigned long start = millis();
  for (size_t left = books.size(); left > 0 && millis() - start < PUSH_BUDGET_MS; left--) {
    QueuedBook book = std::move(books.front());
    books.erase(books.begin());
    // Saved before the attempt, so a book that crashes the upload is not retried on every sleep.
    saveQueue(books);
    const PushResult result = pushBook(book.path);
    if (result == PushResult::Uploaded || result == PushResult::Dropped) continue;
    if (result == PushResult::Retry && ++book.failures >= MAX_FAILED_ATTEMPTS) {
      LOG_ERR("SYNC", "Sync on sleep: %s failed %u times; dropped", book.path.c_str(),
              static_cast<unsigned>(book.failures));
      continue;
    }
    // Behind the others, so one failing book does not hold them up.
    books.push_back(std::move(book));
    saveQueue(books);
    if (result == PushResult::Stop) break;
  }
}
