#pragma once

#include <optional>
#include <string>

// A book whose cache directory is "<path>.cache"; a missing book.bin there means no cache.
inline int fakeSpineCount = 10;
inline bool fakeLoadFails = false;

class Epub {
 public:
  struct SyncMetadata {
    std::string isbn, asin, series;
    std::optional<float> seriesIndex;
  };
  Epub(const std::string& path, const char*) : path(path) {}
  std::string getCachePath() const { return path + ".cache"; }
  void setupCacheDir() {}
  bool load(bool, bool) { return !fakeLoadFails; }
  int getSpineItemsCount() const { return fakeSpineCount; }
  std::string getTitle() const { return "Title"; }
  std::string getAuthor() const { return "Author"; }
  bool loadSyncMetadata(SyncMetadata&) { return false; }

 private:
  std::string path;
};
