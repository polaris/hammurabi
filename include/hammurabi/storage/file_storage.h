#ifndef HAMMURABI_STORAGE_FILE_STORAGE_H
#define HAMMURABI_STORAGE_FILE_STORAGE_H

#include <hammurabi/raft/node.h>
#include <hammurabi/raft/types.h>
#include <hammurabi/storage/file.h>

#include <filesystem>
#include <span>
#include <vector>

namespace hammurabi::storage {

// The persistent state of one node, in one directory (section 5.7):
//   hard_state   term and vote; replaced atomically: temp file, sync, rename, sync the directory
//   lock         locked while a file_storage is open: two servers on one directory would destroy its data
// Every write is synced before the call returns, so the node may speak as soon as it gets control back.
class file_storage final : public raft::storage {
public:
    // Creates the directory if needed. Throws std::runtime_error if another file_storage has it open.
    explicit file_storage(std::filesystem::path directory);

    [[nodiscard]] raft::persistent_state load() override; // throws std::runtime_error on a corrupt hard_state
    void save_hard_state(const raft::hard_state& state) override;
    void append(std::span<const raft::log_entry> entries) override;
    void truncate(raft::log_index first_removed) override;

private:
    std::filesystem::path directory_;
    file lock_;
    std::vector<raft::log_entry> log_; // in memory until step 6.4
};

} // namespace hammurabi::storage

#endif // HAMMURABI_STORAGE_FILE_STORAGE_H
