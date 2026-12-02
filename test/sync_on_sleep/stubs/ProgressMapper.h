#pragma once

#include <Epub.h>

#include <memory>
#include <string>

#include "CrossPointPosition.h"

struct SavedProgressPosition {
  std::string xpath;
  float percentage;
};

struct ProgressMapper {
  // Encodes the position so the test can check what was uploaded.
  static SavedProgressPosition toSavedProgress(const std::shared_ptr<Epub>&, const CrossPointPosition& pos) {
    return {"/spine" + std::to_string(pos.spineIndex) + "/page" + std::to_string(pos.pageNumber) +
                (pos.hasVisibleTextOffset ? "/offset" + std::to_string(pos.visibleTextOffset) : ""),
            0.5f};
  }
};
