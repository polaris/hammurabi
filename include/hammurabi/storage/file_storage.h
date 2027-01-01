#ifndef HAMMURABI_STORAGE_FILE_STORAGE_H
#define HAMMURABI_STORAGE_FILE_STORAGE_H

#include <hammurabi/raft/node.h>
#include <hammurabi/raft/types.h>
#include <hammurabi/storage/file.h>

#include <cstdint>
#include <filesystem>
#include <span>
#include <vector>

namespace hammurabi::storage {

// The persistent state of one node, in one directory (sections 5.7 and 5.13):
//   hard_state   term and vote; replaced atomically: temp file, sync, rename, sync the directory
//   snapshot     the latest snapshot; replaced atomically like hard_state
//   log          a header with the index of the first record, then append-only records
//                [u32 length][u32 crc32][encoded log_entry]; a torn tail is cut off on load. After a snapshot, a new
//                log with the records after it replaces the old one, atomically like hard_state.
//   lock         locked while a file_storage is open: two servers on one directory would destroy its data
// Every write is synced before the call returns, so the node may speak as soon as it gets control back.
class file_storage final : public raft::storage {
public:
    // Creates the directory and an empty log if needed. Throws std::runtime_error if another file_storage has the
    // directory open.
    explicit file_storage(std::filesystem::path directory);

    // Throws std::runtime_error on a corrupt hard_state or snapshot, and on a log without a valid header: older
    // versions of hammurabi wrote logs without one.
    [[nodiscard]] raft::persistent_state load() override;
    void save_hard_state(const raft::hard_state& state) override;
    void append(std::span<const raft::log_entry> entries) override; // one sync per batch
    void truncate(raft::log_index first_removed) override;
    void save_snapshot(const raft::snapshot& s) override; // the snapshot file, then a log without the entries it covers

    // How many bytes load() cut off the end of the log: a record that a crash left incomplete, or one whose CRC
    // does not match. The host logs a warning if this is not 0.
    [[nodiscard]] std::uint64_t discarded_bytes() const { return discarded_bytes_; }

private:
    // Replaces the log by one that starts at index first: a new header, then the records from first on.
    void replace_log(raft::log_index first);

    std::filesystem::path directory_;
    file lock_;
    file log_;
    raft::log_index first_index_ = 1;    // the index of the first record, from the header
    std::vector<std::uint64_t> offsets_; // file offset of each record: entry i starts at offsets_[i - first_index_]
    std::uint64_t end_ = 0;              // file offset after the last record
    std::uint64_t discarded_bytes_ = 0;
};

} // namespace hammurabi::storage

#endif // HAMMURABI_STORAGE_FILE_STORAGE_H
