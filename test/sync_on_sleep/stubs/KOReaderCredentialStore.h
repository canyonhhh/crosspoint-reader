#pragma once

struct FakeSyncStore {
  bool syncOnSleep = true;
  bool credentials = true;
  bool getSyncOnSleep() const { return syncOnSleep; }
  bool hasCredentials() const { return credentials; }
  bool supportsRichProgress() const { return false; }
  bool getSendMetadata() const { return false; }
  bool supportsExtendedMetadata() const { return false; }
};
inline FakeSyncStore fakeSyncStore;
#define KOREADER_STORE fakeSyncStore
