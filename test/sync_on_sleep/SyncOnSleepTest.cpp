#include <Epub.h>
#include <HalStorage.h>
#include <KOReaderCredentialStore.h>
#include <KOReaderSyncClient.h>

#include <cassert>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "sync/SyncEngine.h"

// The network side of the engine is replaced: the queue is under test.
int KOReaderSyncClient::lastHttpCode = 0;
namespace {
constexpr const char* QUEUE = "/.crosspoint/sync_on_sleep.txt";
std::vector<KOReaderProgress> uploads;
std::vector<std::string> attempts;
std::vector<std::string> queueDuringAttempt;
std::map<std::string, std::pair<KOReaderSyncClient::Error, int>> pushFailures;  // document -> error, HTTP code
}  // namespace

std::string syncEngine::documentId(const std::string& bookPath) { return "id:" + bookPath; }
bool syncEngine::syncExtensions(const std::string&, const std::string&) { return true; }
KOReaderSyncClient::Error syncEngine::push(const KOReaderProgress& progress) {
  attempts.push_back(progress.document);
  queueDuringAttempt.push_back(fake::files.count(QUEUE) ? fake::files[QUEUE] : "");
  fakeMillis += 10 * 1000;  // each upload takes 10 s
  const auto failure = pushFailures.find(progress.document);
  if (failure != pushFailures.end()) {
    KOReaderSyncClient::lastHttpCode = failure->second.second;
    return failure->second.first;
  }
  KOReaderSyncClient::lastHttpCode = 200;
  uploads.push_back(progress);
  return KOReaderSyncClient::OK;
}

namespace {
void reset() {
  fake::files.clear();
  fake::failWrites = false;
  fakeSyncStore = {};
  fakeSpineCount = 10;
  fakeLoadFails = false;
  uploads.clear();
  attempts.clear();
  queueDuringAttempt.clear();
  pushFailures.clear();
}

// A book with a cache and a saved position (the reader's 10-byte progress.bin).
void addBook(const std::string& path, const uint16_t spine = 2, const uint16_t page = 3) {
  fake::files[path] = "epub";
  fake::files[path + ".cache/book.bin"] = "meta";
  const char data[10] = {static_cast<char>(spine),
                         static_cast<char>(spine >> 8),
                         static_cast<char>(page),
                         static_cast<char>(page >> 8),
                         20,
                         0,
                         0x34,
                         0x12,
                         0,
                         0};
  fake::files[path + ".cache/progress.bin"] = std::string(data, sizeof(data));
}

std::string queue() { return fake::files.count(QUEUE) ? fake::files[QUEUE] : ""; }

void queuesOnceAndFollowsMoves() {
  reset();
  syncEngine::queueSleepPush("/a.epub");
  syncEngine::queueSleepPush("/b.epub");
  syncEngine::queueSleepPush("/a.epub");
  assert(queue() == "/a.epub\n/b.epub\n");
  syncEngine::sleepBookMoved("/a.epub", "/Read/a.epub");
  assert(queue() == "/Read/a.epub\n/b.epub\n");
  syncEngine::sleepBookMoved("/c.epub", "/Read/c.epub");
  assert(queue() == "/Read/a.epub\n/b.epub\n");
}

void nothingQueuedWhenOff() {
  reset();
  fakeSyncStore.syncOnSleep = false;
  syncEngine::queueSleepPush("/a.epub");
  assert(!syncEngine::sleepPushPending());
  assert(queue().empty());
}

void turningOffDiscardsTheQueue() {
  reset();
  syncEngine::queueSleepPush("/a.epub");
  assert(syncEngine::sleepPushPending());
  fakeSyncStore.syncOnSleep = false;
  assert(!syncEngine::sleepPushPending());
  assert(!fake::files.count(QUEUE));
}

void fullQueueDropsTheOldest() {
  reset();
  for (int i = 0; i < 17; i++) syncEngine::queueSleepPush("/" + std::to_string(i) + ".epub");
  assert(queue().rfind("/1.epub\n", 0) == 0);
  assert(queue().find("/16.epub\n") != std::string::npos);
}

void pushesEveryBookAndClearsTheQueue() {
  reset();
  addBook("/a.epub", 2, 3);
  addBook("/b.epub", 4, 5);
  syncEngine::queueSleepPush("/a.epub");
  syncEngine::queueSleepPush("/b.epub");
  syncEngine::pushQueuedProgress();
  assert(uploads.size() == 2);
  assert(uploads[0].document == "id:/a.epub" && uploads[0].progress == "/spine2/page3/offset4660");
  assert(uploads[1].document == "id:/b.epub" && uploads[1].progress == "/spine4/page5/offset4660");
  assert(!syncEngine::sleepPushPending());
}

void finishedBookUploadsTheEndOfTheLastChapter() {
  reset();
  addBook("/legacy.epub", 10, 0);  // one past the last of 10 chapters
  addBook("/onepage.epub", 9, 0);  // the only page of the last chapter
  addBook("/lastpage.epub", 9, 19);
  addBook("/middle.epub", 9, 18);
  for (const char* path : {"/legacy.epub", "/onepage.epub", "/lastpage.epub", "/middle.epub"}) {
    syncEngine::queueSleepPush(path);
  }
  fake::files["/onepage.epub.cache/progress.bin"][4] = 1;  // a chapter of one page
  syncEngine::pushQueuedProgress();
  assert(uploads.size() == 4);
  for (int i = 0; i < 3; i++) assert(uploads[i].progress == "/spine9/page1");
  assert(uploads[3].progress == "/spine9/page18/offset4660");
}

void goneBooksAreDropped() {
  reset();
  addBook("/nocache.epub");
  fake::files.erase("/nocache.epub.cache/book.bin");
  addBook("/noposition.epub");
  fake::files.erase("/noposition.epub.cache/progress.bin");
  addBook("/ok.epub");
  for (const char* path : {"/deleted.epub", "/nocache.epub", "/noposition.epub", "/ok.epub"}) {
    syncEngine::queueSleepPush(path);
  }
  syncEngine::pushQueuedProgress();
  assert(uploads.size() == 1 && uploads[0].document == "id:/ok.epub");
  assert(!syncEngine::sleepPushPending());
}

void networkFailureKeepsEverythingWithoutCounting() {
  reset();
  addBook("/a.epub");
  addBook("/b.epub");
  syncEngine::queueSleepPush("/a.epub");
  syncEngine::queueSleepPush("/b.epub");
  pushFailures["id:/a.epub"] = {KOReaderSyncClient::NETWORK_ERROR, -1};
  syncEngine::pushQueuedProgress();
  assert(attempts.size() == 1);  // stopped at the first book
  assert(queue() == "/b.epub\n/a.epub\n");
  // A server that is down (5xx) stops the same way.
  pushFailures["id:/b.epub"] = {KOReaderSyncClient::SERVER_ERROR, 503};
  attempts.clear();
  syncEngine::pushQueuedProgress();
  assert(attempts.size() == 1 && queue() == "/a.epub\n/b.epub\n");
}

void refusedBookMovesBackAndIsDroppedAfterFiveSleeps() {
  reset();
  addBook("/bad.epub");
  addBook("/good.epub");
  syncEngine::queueSleepPush("/bad.epub");
  syncEngine::queueSleepPush("/good.epub");
  pushFailures["id:/bad.epub"] = {KOReaderSyncClient::SERVER_ERROR, 413};
  syncEngine::pushQueuedProgress();
  assert(uploads.size() == 1 && uploads[0].document == "id:/good.epub");
  assert(queue() == "/bad.epub\t1\n");
  // Reading it again gives the new position fresh attempts.
  syncEngine::queueSleepPush("/bad.epub");
  assert(queue() == "/bad.epub\n");
  for (int sleep = 1; sleep <= 5; sleep++) {
    assert(syncEngine::sleepPushPending());
    syncEngine::pushQueuedProgress();
  }
  assert(!syncEngine::sleepPushPending());
}

void loadFailureIsRetried() {
  reset();
  addBook("/a.epub");
  syncEngine::queueSleepPush("/a.epub");
  fakeLoadFails = true;
  syncEngine::pushQueuedProgress();
  assert(uploads.empty() && queue() == "/a.epub\t1\n");
  fakeLoadFails = false;
  syncEngine::pushQueuedProgress();
  assert(uploads.size() == 1 && !syncEngine::sleepPushPending());
}

void budgetLeavesTheRestQueued() {
  reset();
  // At 10 s per upload, a 60 s budget cannot cover 16 books.
  for (int i = 0; i < 16; i++) {
    const std::string path = "/" + std::to_string(i) + ".epub";
    addBook(path);
    syncEngine::queueSleepPush(path);
  }
  syncEngine::pushQueuedProgress();
  assert(uploads.size() == 6);
  assert(syncEngine::sleepPushPending());
  syncEngine::pushQueuedProgress();
  syncEngine::pushQueuedProgress();
  assert(uploads.size() == 16 && !syncEngine::sleepPushPending());
}

void eachBookLeavesTheQueueBeforeItsAttempt() {
  reset();
  addBook("/a.epub");
  addBook("/b.epub");
  syncEngine::queueSleepPush("/a.epub");
  syncEngine::queueSleepPush("/b.epub");
  // A crash during an upload must not leave that book first in line for every sleep.
  syncEngine::pushQueuedProgress();
  assert(queueDuringAttempt.size() == 2 && queueDuringAttempt[0] == "/b.epub\n" && queueDuringAttempt[1].empty());
}

void failedWriteKeepsTheQueue() {
  reset();
  addBook("/a.epub");
  addBook("/b.epub");
  syncEngine::queueSleepPush("/a.epub");
  syncEngine::queueSleepPush("/b.epub");
  pushFailures["id:/a.epub"] = {KOReaderSyncClient::NETWORK_ERROR, -1};
  fake::failWrites = true;
  syncEngine::pushQueuedProgress();
  assert(uploads.empty() && queue() == "/a.epub\n/b.epub\n");
}

void readsTheBackupOfAnInterruptedWrite() {
  reset();
  addBook("/a.epub");
  fake::files[std::string(QUEUE) + ".bak"] = "/a.epub\n";
  assert(syncEngine::sleepPushPending());
  syncEngine::queueSleepPush("/b.epub");
  assert(queue() == "/a.epub\n/b.epub\n");
}

void tooLargeQueueDropsTheOldest() {
  reset();
  const std::string longName(3000, 'x');
  for (int i = 0; i < 4; i++) syncEngine::queueSleepPush("/" + std::to_string(i) + longName);
  assert(queue().size() <= 8 * 1024);
  assert(queue().rfind("/0", 0) != 0);
  assert(queue().find("/3" + longName) != std::string::npos);
}
}  // namespace

int main() {
  queuesOnceAndFollowsMoves();
  nothingQueuedWhenOff();
  turningOffDiscardsTheQueue();
  fullQueueDropsTheOldest();
  pushesEveryBookAndClearsTheQueue();
  finishedBookUploadsTheEndOfTheLastChapter();
  goneBooksAreDropped();
  networkFailureKeepsEverythingWithoutCounting();
  refusedBookMovesBackAndIsDroppedAfterFiveSleeps();
  loadFailureIsRetried();
  budgetLeavesTheRestQueued();
  eachBookLeavesTheQueueBeforeItsAttempt();
  failedWriteKeepsTheQueue();
  readsTheBackupOfAnInterruptedWrite();
  tooLargeQueueDropsTheOldest();
  std::puts("SyncOnSleep tests passed");
  return 0;
}
