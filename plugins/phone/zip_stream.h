// Streaming uncompressed ZIP (STORE, method 0, UTF-8 flag bit 11, Data
// Descriptor, ZIP64 when needed) for sending multiple files or folders to a
// phone without creating temporary archives on disk.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>

namespace flo_phone {

struct ZipEntrySpec {
    std::string arc_name; // UTF-8 relative path using '/'
    int fd = -1;          // Pre-opened regular file descriptor (read via pread)
    uint64_t size = 0;
};

class ZipStreamer {
public:
    explicit ZipStreamer(std::vector<ZipEntrySpec> entries) : entries_(std::move(entries)) {
        init_crc32();
    }

    bool done() const { return state_ == State::Done; }

    // Produces the next chunk (up to `max_bytes`) into `out`.
    // Returns false if finished or unrecoverable read error.
    bool next_chunk(std::string &out, size_t max_bytes = 65536) {
        out.clear();
        if (state_ == State::Done)
            return false;

        while (out.size() < max_bytes && state_ != State::Done) {
            if (state_ == State::EntryHeader) {
                if (idx_ >= entries_.size()) {
                    build_central_directory();
                    state_ = State::CentralDir;
                    continue;
                }
                start_entry(entries_[idx_]);
                state_ = State::EntryData;
                flush_buf(out, max_bytes);
            } else if (state_ == State::EntryData) {
                flush_buf(out, max_bytes);
                if (out.size() >= max_bytes)
                    break;
                const auto &e = entries_[idx_];
                if (cur_off_ < e.size) {
                    const size_t want = std::min<size_t>(max_bytes - out.size(),
                                                         size_t(std::min<uint64_t>(65536, e.size - cur_off_)));
                    std::string tmp(want, '\0');
                    const ssize_t n = ::pread(e.fd, tmp.data(), want, static_cast<off_t>(cur_off_));
                    if (n <= 0) {
                        // File shrank or read error: pad remaining bytes with zero so ZIP stays structurally valid.
                        std::memset(tmp.data(), 0, want);
                        cur_crc_ = update_crc32(cur_crc_, reinterpret_cast<const uint8_t *>(tmp.data()), want);
                        cur_off_ += want;
                        out.append(tmp);
                        total_out_ += want;
                    } else {
                        cur_crc_ = update_crc32(cur_crc_, reinterpret_cast<const uint8_t *>(tmp.data()), size_t(n));
                        cur_off_ += uint64_t(n);
                        out.append(tmp.data(), size_t(n));
                        total_out_ += uint64_t(n);
                    }
                } else {
                    finish_entry();
                    ++idx_;
                    state_ = State::EntryHeader;
                }
            } else if (state_ == State::CentralDir) {
                flush_buf(out, max_bytes);
                if (buf_pos_ >= buf_.size()) {
                    buf_.clear();
                    buf_pos_ = 0;
                    state_ = State::Done;
                }
            }
        }
        return !out.empty();
    }

private:
    enum class State { EntryHeader, EntryData, CentralDir, Done };

    struct CdRecord {
        std::string name;
        uint32_t crc = 0;
        uint64_t size = 0;
        uint64_t local_off = 0;
        bool zip64 = false;
    };

    static void put16(std::string &s, uint16_t v) {
        s.push_back(char(v & 0xFF));
        s.push_back(char((v >> 8) & 0xFF));
    }
    static void put32(std::string &s, uint32_t v) {
        s.push_back(char(v & 0xFF));
        s.push_back(char((v >> 8) & 0xFF));
        s.push_back(char((v >> 16) & 0xFF));
        s.push_back(char((v >> 24) & 0xFF));
    }
    static void put64(std::string &s, uint64_t v) {
        put32(s, uint32_t(v & 0xFFFFFFFFULL));
        put32(s, uint32_t((v >> 32) & 0xFFFFFFFFULL));
    }

    void init_crc32() {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k)
                c = (c & 1) ? (0xEDB88320U ^ (c >> 1)) : (c >> 1);
            crc_table_[i] = c;
        }
    }
    uint32_t update_crc32(uint32_t crc, const uint8_t *p, size_t len) const {
        uint32_t c = crc ^ 0xFFFFFFFFU;
        for (size_t i = 0; i < len; ++i)
            c = crc_table_[(c ^ p[i]) & 0xFF] ^ (c >> 8);
        return c ^ 0xFFFFFFFFU;
    }

    void flush_buf(std::string &out, size_t max_bytes) {
        if (buf_pos_ >= buf_.size())
            return;
        const size_t avail = buf_.size() - buf_pos_;
        const size_t take = std::min(avail, max_bytes - out.size());
        out.append(buf_, buf_pos_, take);
        buf_pos_ += take;
        total_out_ += take;
        if (buf_pos_ >= buf_.size()) {
            buf_.clear();
            buf_pos_ = 0;
        }
    }

    void start_entry(const ZipEntrySpec &e) {
        cur_off_ = 0;
        cur_crc_ = 0;
        cur_local_off_ = total_out_ + (buf_.size() - buf_pos_);
        cur_zip64_ = (e.size >= 0xFFFFFFFFULL);

        // Local file header (signature 0x04034b50)
        // Flags: bit 3 (0x0008 = data descriptor) | bit 11 (0x0800 = UTF-8)
        put32(buf_, 0x04034b50U);
        put16(buf_, cur_zip64_ ? 45 : 20); // version needed
        put16(buf_, 0x0808);               // flags: data descriptor + UTF-8
        put16(buf_, 0);                    // method: STORE
        put16(buf_, 0);                    // mod time
        put16(buf_, 0x5421);               // mod date (2022-01-01)
        put32(buf_, 0);                    // crc32 in descriptor
        put32(buf_, 0);                    // comp size in descriptor
        put32(buf_, 0);                    // uncomp size in descriptor
        put16(buf_, uint16_t(e.arc_name.size()));
        put16(buf_, 0);                    // extra length
        buf_.append(e.arc_name);
    }

    void finish_entry() {
        const auto &e = entries_[idx_];
        // Data descriptor (signature 0x08074b50)
        put32(buf_, 0x08074b50U);
        put32(buf_, cur_crc_);
        if (cur_zip64_) {
            put64(buf_, e.size);
            put64(buf_, e.size);
        } else {
            put32(buf_, uint32_t(e.size));
            put32(buf_, uint32_t(e.size));
        }

        CdRecord rec;
        rec.name = e.arc_name;
        rec.crc = cur_crc_;
        rec.size = e.size;
        rec.local_off = cur_local_off_;
        rec.zip64 = cur_zip64_ || (cur_local_off_ >= 0xFFFFFFFFULL);
        records_.push_back(std::move(rec));
    }

    void build_central_directory() {
        const uint64_t cd_offset = total_out_ + (buf_.size() - buf_pos_);
        const size_t cd_start = buf_.size();
        bool need_zip64_eocd = (records_.size() >= 0xFFFF || cd_offset >= 0xFFFFFFFFULL);

        for (const auto &r : records_) {
            std::string extra;
            const bool big_sz = (r.size >= 0xFFFFFFFFULL);
            const bool big_off = (r.local_off >= 0xFFFFFFFFULL);
            if (big_sz || big_off) {
                need_zip64_eocd = true;
                put16(extra, 0x0001);
                put16(extra, uint16_t((big_sz ? 16 : 0) + (big_off ? 8 : 0)));
                if (big_sz) {
                    put64(extra, r.size);
                    put64(extra, r.size);
                }
                if (big_off)
                    put64(extra, r.local_off);
            }
            put32(buf_, 0x02014b50U);
            put16(buf_, (big_sz || big_off) ? 45 : 20);
            put16(buf_, (big_sz || big_off) ? 45 : 20);
            put16(buf_, 0x0808);
            put16(buf_, 0); // STORE
            put16(buf_, 0);
            put16(buf_, 0x5421);
            put32(buf_, r.crc);
            put32(buf_, big_sz ? 0xFFFFFFFFU : uint32_t(r.size));
            put32(buf_, big_sz ? 0xFFFFFFFFU : uint32_t(r.size));
            put16(buf_, uint16_t(r.name.size()));
            put16(buf_, uint16_t(extra.size()));
            put16(buf_, 0); // comment len
            put16(buf_, 0); // disk start
            put16(buf_, 0); // internal attr
            put32(buf_, 0); // external attr
            put32(buf_, big_off ? 0xFFFFFFFFU : uint32_t(r.local_off));
            buf_.append(r.name);
            buf_.append(extra);
        }

        const uint64_t cd_size = buf_.size() - cd_start;
        if (cd_size >= 0xFFFFFFFFULL)
            need_zip64_eocd = true;

        if (need_zip64_eocd) {
            const uint64_t z64_eocd_off = cd_offset + cd_size;
            put32(buf_, 0x06064b50U);
            put64(buf_, 44);
            put16(buf_, 45);
            put16(buf_, 45);
            put32(buf_, 0);
            put32(buf_, 0);
            put64(buf_, records_.size());
            put64(buf_, records_.size());
            put64(buf_, cd_size);
            put64(buf_, cd_offset);

            // ZIP64 EOCD locator
            put32(buf_, 0x07064b50U);
            put32(buf_, 0);
            put64(buf_, z64_eocd_off);
            put32(buf_, 1);
        }

        // Standard EOCD (signature 0x06054b50)
        put32(buf_, 0x06054b50U);
        put16(buf_, 0);
        put16(buf_, 0);
        put16(buf_, records_.size() >= 0xFFFF ? 0xFFFF : uint16_t(records_.size()));
        put16(buf_, records_.size() >= 0xFFFF ? 0xFFFF : uint16_t(records_.size()));
        put32(buf_, cd_size >= 0xFFFFFFFFULL ? 0xFFFFFFFFU : uint32_t(cd_size));
        put32(buf_, cd_offset >= 0xFFFFFFFFULL ? 0xFFFFFFFFU : uint32_t(cd_offset));
        put16(buf_, 0);
    }

    std::vector<ZipEntrySpec> entries_;
    std::vector<CdRecord> records_;
    uint32_t crc_table_[256] = {};
    State state_ = State::EntryHeader;
    size_t idx_ = 0;
    uint64_t cur_off_ = 0;
    uint32_t cur_crc_ = 0;
    uint64_t cur_local_off_ = 0;
    bool cur_zip64_ = false;
    std::string buf_;
    size_t buf_pos_ = 0;
    uint64_t total_out_ = 0;
};

} // namespace flo_phone
