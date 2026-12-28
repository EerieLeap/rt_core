#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <zephyr/kernel.h>

#include "subsys/assets/asset_kind.h"
#include "subsys/assets/asset_provider.h"
#include "subsys/assets/asset_store.h"
#include "subsys/assets/assets_manager.h"
#include "subsys/smp/smp_group.h"
#include "subsys/threading/work_queue_task.h"
#include "subsys/threading/work_queue_thread.h"

namespace eerie_leap::subsys::assets::smp {

using eerie_leap::subsys::smp::SmpGroup;
using eerie_leap::subsys::threading::WorkQueueTask;
using eerie_leap::subsys::threading::WorkQueueTaskResult;
using eerie_leap::subsys::threading::WorkQueueThread;

/**
 * @brief SMP `assets` group: lists the asset kinds a unit serves, and lists, downloads, uploads and
 *        deletes their files.
 *
 * Every handler only builds a small job and waits for it. The job decodes the request, checks it,
 * does the file I/O and encodes the response on the configuration work queue, so the MCUmgr stack
 * stays small and never unwinds an exception, and the group's state needs no lock: it is touched
 * only by jobs and the idle task, which run on that queue.
 *
 * The kinds come from the AssetsManager registry, each with its own store, extensions, access
 * mask, size cap and in-use check; a kind that is not registered is UNKNOWN_KIND. A kind may have
 * built-in files (AssetProvider::built_ins) that the group serves from flash, read-only. A name must pass
 * AssetStore::IsValidName() for the kind. File I/O fails with UNAVAILABLE while the kind's volume is
 * not mounted.
 *
 * One download is open at a time (the read session). It is closed on completion, on an error that
 * invalidates it, when another file is asked for, and after
 * CONFIG_EERIE_LEAP_SMP_ASSETS_SESSION_TIMEOUT_MS of inactivity. A running CRC32 covers the file from
 * its start up to the farthest byte read. Closing a session keeps that CRC in a checkpoint, so that
 * a client which comes back to the file at an offset past its start continues without the unit
 * reading it again. A download from the start never uses a checkpoint: the file may have changed.
 *
 * A file that another writer appends to while it is open (AssetProvider::get_growing_size, the log
 * being written) is growing. WRITE, DELETE and RENAME refuse it with IN_USE whatever the kind's
 * is_in_use says, and READ and STAT refuse it unless the request says
 * `growing: true`; with it they serve the file up to the size the provider reports, which is what the
 * writer has synced. The read session of a growing file follows it: a request at or past what the
 * session had opened gets the bytes the writer has synced since, and the CRC goes on. The session is
 * not closed by its last chunk, and a checkpoint it leaves continues a later request at any offset
 * up to the size now synced (the file need not be the size it was). Once the writer has closed the
 * file, what a session or checkpoint of it knew is not continued: the close rewrites bytes of the
 * header. A request at `off > 0` that would continue it answers CHANGED when it said `growing: true`
 * (the session ends without a checkpoint), and reads the closed file afresh when it did not.
 *
 * One upload is open at a time (the upload session), with a token, as in the `config` group. Its
 * data goes to a staged file on the kind's volume (AssetStore::BeginWrite()), which no listing
 * shows; the last chunk checks the CRC32 and renames it onto the asset. A failure of the file
 * system, a CRC mismatch, data beyond `len`, a file that went into use, a kind or volume that went
 * away and CONFIG_EERIE_LEAP_SMP_ASSETS_SESSION_TIMEOUT_MS of inactivity end the upload: the staged
 * file is deleted and the asset stays as it was. BAD_OFFSET, BAD_TOKEN and BUSY answer a request
 * and leave the session as it was. A client whose answer got lost may send a chunk again: the first
 * chunk, while nothing came after it, gets the session's token instead of BUSY; the last one, after
 * the commit, gets the same answer again; and a file sent in one chunk, which the unit stored, gets
 * its token again for the same request without one.
 *
 * A checkpoint is good for the file system's mount and the store's writes as they were when it was
 * taken (AssetStore::GetGeneration()): a remount or a write through the store, a same-size overwrite
 * say, ends it. A stored upload leaves a checkpoint of the whole file, so that STAT and a download
 * resumed after it need not read the file.
 */
class AssetsMgmtGroup : public SmpGroup<AssetsMgmtGroup> {
public:
    /** @brief Command IDs. */
    enum class Command : uint8_t {
        /// Read, empty body: `{kinds: [{kind, name, dir, access, max, ext: [tstr...], avail, fmt?, fmts?,
        /// cmps?, free?, used?}]}`, ordered by `kind`. `name` is the kind's name, `dir` its directory on the volume,
        /// `access` the AssetAccess bits, `max` the largest upload (0 for none), `ext` the extensions
        /// with their dot and `avail` whether the volume is mounted now. `free` and `used` (bytes on the
        /// kind's volume) are sent only while `avail` is true; `free` is the number WRITE checks `len`
        /// against, and only a hint: files take whole blocks, so a `len` below it can still be NO_SPACE.
        /// `fmt` (the display's native LVGL colour format with alpha, for a kind of images the unit draws) is
        /// there for a kind that sets AssetProvider::pixel_format. `fmts` and `cmps` (the colour formats and
        /// the compression methods, LVGL's numbers, of the kind's self-describing image files) are there for a
        /// kind that sets AssetProvider::image.formats and image.compressions. None of the three is sent otherwise.
        KINDS = 0,
        /// Read `{kind, off?}`: `{entries: [{name, size, end_ms?, builtin?, growing?, img?}], next?}`. The files of the
        /// kind with a valid name from position `off` (0 when absent), as many as fit into the response.
        /// Request the rest from `next` until it is absent: a page can be empty, and `next` present,
        /// when the entries around it are no assets. Needs no access bit. An entry the provider reports
        /// as growing has the size it reports and `growing: true`, and no `end_ms`. A stored file of a kind
        /// with AssetProvider::image.get_info, when that answers its facts, has `img: {w, h, cf, cmp?}`: the
        /// image's width and height in pixels, its LVGL colour format and, only when it is compressed, the
        /// LVGL compression method. A built-in never has it.
        ///
        /// The positions are the kind's built-in files first (AssetProvider::built_ins: position n is
        /// the n-th, listed with `builtin: true`), then the stored files, at the number of built-ins
        /// plus their directory position. A stored file whose name is a built-in's (ASCII case ignored)
        /// is not listed: the built-in wins. A kind without built-ins lists from the directory alone.
        /// LIST needs the kind's volume, built-ins or not: it answers UNAVAILABLE while the volume is
        /// not mounted, where READ and STAT of a built-in still work.
        LIST = 1,
        /// Read `{kind, name, off, growing?}`: `{off, data, growing?}`, plus `len` (the size of the file) at
        /// `off = 0`, and `crc` (CRC32/IEEE of the whole file) in the chunk that ends at `len`. A request at
        /// `off = len` answers empty data and `crc`. Every chunk but the last has the same length,
        /// whatever its offset, so a client can request several at multiples of the first one's.
        /// Checked in this order: the kind, its READ bit, the name (BAD_NAME), then, for a file that
        /// is not a built-in, the volume (UNAVAILABLE), NOT_FOUND and IN_USE. A built-in is read in
        /// place from flash (a name matches ignoring ASCII case): it needs no volume, is never in use
        /// and opens no session; its `crc` is summed from the span in the last chunk.
        ///
        /// A growing file (AssetProvider::get_growing_size) is IN_USE unless the request says
        /// `growing: true`. With it, `len` and the file end at the size the provider reports (the
        /// writer's last sync), `crc` covers everything up to it, `off = len` answers empty data and
        /// `crc`, and a request past it is BAD_OFFSET with `len`, the size by then. Every successful
        /// answer carries `growing: true`. The session is kept after the last chunk, and a request at or past
        /// the size the session had opened gets the file's new bytes. A request at `off > 0` that
        /// would continue a session or checkpoint of the file from before it was closed answers
        /// CHANGED if it said `growing: true`; `off = 0` starts over.
        READ = 2,
        /// Write `{kind, name, off, data}`, plus `len` (the size of the file) and `crc` (CRC32/IEEE of
        /// the whole file) at `off = 0`, `tok` after: `{off, tok}`, the offset to send next (`len` once
        /// the file is stored), and the session's token in the answer to `off = 0` only. A chunk must
        /// start where the last one ended: otherwise the error carries `off`, where to go on.
        ///
        /// The first chunk is checked in this order: the kind, its WRITE bit, the name, whether it is
        /// a built-in's (BUILT_IN), the volume, the size (TOO_LARGE), the content (BAD_CONTENT), whether
        /// the file is in use, whether an upload is open (BUSY, unless it is this chunk sent again, or the
        /// owner's token starts it over) and the room on the volume (NO_SPACE). The owner's restart aborts
        /// its old upload before the room is looked at, so the room its staged file held counts. A staged
        /// file left on the volume with no upload open is stale and deleted before the room is looked at.
        ///
        /// A kind with AssetProvider::check_content has the first min(`len`, content_head_size) bytes of
        /// the file judged as soon as the unit holds them: on the first chunk when it is that long, which
        /// every real client's is. BAD_CONTENT carries `msg`, the reason. When a client's chunks split the
        /// head, the chunk that completes it is refused, which ends the upload: the staged file is deleted
        /// and the asset stays as it was. A first chunk sent again, its answer lost, is judged again and
        /// answered the same. The last chunk is not judged again: its CRC proves the bytes are those the
        /// head described.
        ///
        /// The last chunk can answer IN_USE as well: the file is asked again whether it is in use just
        /// before it is replaced, and the upload ends if it is.
        WRITE = 3,
        /// Write `{kind, name}`: `{}`. Checked in this order: the kind, its DELETE bit, the name
        /// (BAD_NAME), whether it is a built-in's (BUILT_IN), the volume, NOT_FOUND, IN_USE.
        DELETE = 4,
        /// Read `{kind, name, growing?}`: `{len, crc?, growing?}`. The size of the file and, unless it is above
        /// CONFIG_EERIE_LEAP_SMP_ASSETS_STAT_CRC_MAX_SIZE and no current checkpoint covers it, the
        /// CRC32/IEEE of the whole file, the one READ sends. Checked as READ is (the kind, its READ
        /// bit, the name, the volume, NOT_FOUND, IN_USE; a built-in needs no volume and is never in use).
        /// A built-in answers its size and the CRC of its bytes, summed from flash (it is never above
        /// the cap that a stored file's CRC is). A growing file is IN_USE without `growing: true`; with it
        /// the answer is the size the provider reports, `crc` only when the open session or the
        /// checkpoint of the file covers exactly that much, and `growing: true`; the file is never
        /// read. A checkpoint taken while a file grew never supplies the CRC of a file that does not
        /// grow now. The CRC comes from the checkpoint when it is
        /// current (the file system was not remounted and no write went through the store since it was
        /// taken) and covers the whole file, otherwise the unit reads the file, and keeps the result as
        /// the checkpoint. An open download is left as it is.
        STAT = 5,
        /// Write `{kind, name, to}`: `{}`. Renames a file of the kind, replacing `to` as a WRITE would.
        /// Checked in this order: the kind, then its WRITE and DELETE bits (DENIED), both names
        /// (BAD_NAME), two names that differ only in ASCII case (BAD_NAME: FAT would delete the file), two
        /// names with different extensions (BAD_NAME: a file's content is judged for the extension it was
        /// uploaded under, and a rename would skip that), whether either name is a built-in's (BUILT_IN), the volume, whether `name` exists
        /// (NOT_FOUND), whether `name` is in use for DELETE and `to` for WRITE (IN_USE), and whether
        /// an upload of either name is open (BUSY). A download of either name is closed first. The checkpoint of `name` goes on as one of `to`.
        RENAME = 6,
    };

    /** @brief Group error codes, returned in the SMP v2 `err` map. */
    enum class Error : uint16_t {
        OK = 0,
        UNKNOWN = 1,
        UNKNOWN_KIND = 2, ///< No provider registered for the kind.
        UNAVAILABLE = 3,  ///< The kind's volume is not mounted (or the unit has none).
        NOT_FOUND = 4,    ///< No such asset.
        BAD_NAME = 5,     ///< Fails AssetStore::IsValidName() for the kind.
        DENIED = 6,       ///< The kind does not allow the operation.
        IN_USE =
            7, ///< The provider's is_in_use refuses the operation, or the file is growing (WRITE, DELETE, RENAME; READ and STAT without `growing`).
        TOO_LARGE = 8,   ///< `len` above the kind's max, or data beyond `len`.
        NO_SPACE = 9,    ///< The volume has no room for `len`, or filled up.
        BAD_OFFSET = 10, ///< Not the next offset (the error carries `off`), or past the end (it carries `len`).
        BAD_TOKEN = 11,  ///< The token, kind or name does not match the open upload.
        BUSY = 12,       ///< Another client has an upload open.
        CRC_MISMATCH = 13,
        IO_ERROR = 14,
        NO_MEMORY = 15,
        /// The asset is built into the firmware (AssetProvider::built_ins): it can't be replaced,
        /// renamed or deleted.
        BUILT_IN = 16,
        /// The file was closed by its writer after the session or checkpoint a `growing: true` READ
        /// would continue was taken: the close rewrote bytes of its header. Read it again from `off = 0`.
        CHANGED = 17,
        /// The file's content is not what the kind takes (AssetProvider::check_content). The error carries
        /// `msg`, the reason.
        BAD_CONTENT = 18,
    };

    /// Directory entries read for one LIST request: more than one response holds.
    static constexpr size_t MAX_PAGE_ENTRIES = 48;

    /// Names tried for a stored file that a built-in shadows when the group starts: "-uploaded", "-uploaded-2" ...
    static constexpr size_t MAX_SHADOWED_RENAMES = 8;

private:
    struct Job {
        Command command{};
        smp_streamer* ctxt = nullptr;
        int rc = MGMT_ERR_EUNKNOWN;
    };

    struct ReadSession {
        // The provider the file was opened through: a kind registered anew is another session.
        std::shared_ptr<const AssetProvider> provider;
        AssetKind kind{};
        std::string name;
        // Open while the session is.
        AssetReader reader;
        // AssetStore::GetGeneration() from before the file was opened.
        uint64_t generation = 0;
        // CRC32 of the file's bytes [0, crc_end).
        uint32_t crc = 0;
        size_t crc_end = 0;
        // The file was growing when the session opened (and so served up to the provider's size).
        bool is_growing = false;
        int64_t last_activity_ms = 0;
    };

    struct UploadSession {
        AssetKind kind{};
        std::string name;
        // 0 while no upload is open, which is when `writer` is not open either.
        uint32_t token = 0;
        // What the first chunk declared: the size of the file and the CRC32 of all of it.
        size_t length = 0;
        uint32_t declared_crc = 0;
        // CRC32 of what was received.
        uint32_t crc = 0;
        size_t received = 0;
        // Of the first chunk, to tell a first chunk sent again from another client's.
        size_t first_length = 0;
        uint32_t first_crc = 0;
        // The first bytes of the file, kept until check_content has judged them: as many as the check
        // needs, min(length, content_head_size).
        std::array<uint8_t, MAX_CONTENT_HEAD_SIZE> head{};
        size_t head_count = 0;
        size_t head_needed = 0;
        // Whether the head was judged, or the kind has no check.
        bool is_content_checked = true;
        AssetWriter writer;
        int64_t last_activity_ms = 0;
    };

    // The upload that was stored last, to answer its last chunk again when the answer got lost.
    struct LastCommit {
        // 0 when there is none.
        uint32_t token = 0;
        AssetKind kind{};
        std::string name;
        // What the first chunk declared.
        size_t length = 0;
        uint32_t declared_crc = 0;
        // Of the last chunk: where it starts, how long it is, and its CRC32.
        size_t offset = 0;
        size_t chunk_length = 0;
        uint32_t chunk_crc = 0;
        int64_t time_ms = 0;
    };

    // What the last closed read session had computed, for the file at the time.
    struct Checkpoint {
        bool is_valid = false;
        AssetKind kind{};
        std::string name;
        size_t size = 0;
        // AssetStore::GetGeneration() the checkpoint is good for.
        uint64_t generation = 0;
        uint32_t crc = 0;
        size_t crc_end = 0;
        // Taken from a session of a growing file: it continues a request up to the size synced by
        // then, whatever size it had, and nothing once the file is closed.
        bool is_growing = false;
    };

    static const mgmt_handler HANDLERS[];

    std::shared_ptr<AssetsManager> assets_manager_;
    std::shared_ptr<WorkQueueThread> work_queue_thread_;

    std::optional<WorkQueueTask<AssetsMgmtGroup>> job_task_;
    std::optional<WorkQueueTask<AssetsMgmtGroup>> idle_task_;
    // The job a handler waits for; cleared by the job as it finishes, before the handler wakes.
    Job* job_ = nullptr;
    k_sem job_done_{};
    // Set while the group is destroyed: the idle task is not armed again after its last cancel.
    std::atomic<bool> is_stopping_{ false };

    // Chunks pass through it on their way between a file and a response; as large as a response.
    std::pmr::vector<uint8_t> transfer_buffer_;
    ReadSession read_session_;
    Checkpoint checkpoint_;
    UploadSession upload_;
    LastCommit last_commit_;

    int HandleKinds(smp_streamer* ctxt);
    int HandleList(smp_streamer* ctxt);
    int HandleRead(smp_streamer* ctxt);
    int HandleWrite(smp_streamer* ctxt);
    int HandleDelete(smp_streamer* ctxt);
    int HandleStat(smp_streamer* ctxt);
    int HandleRename(smp_streamer* ctxt);

    int RunJob(Command command, smp_streamer* ctxt);
    WorkQueueTaskResult ProcessJob();
    int ExecuteJob(const Job& job);
    WorkQueueTaskResult ProcessIdle();

    int ExecuteKinds(smp_streamer* ctxt);
    int ExecuteList(smp_streamer* ctxt);
    int ExecuteRead(smp_streamer* ctxt);
    int ExecuteWrite(smp_streamer* ctxt);
    int ExecuteDelete(smp_streamer* ctxt);
    int ExecuteStat(smp_streamer* ctxt);
    int ExecuteRename(smp_streamer* ctxt);

    /** @brief Answers a READ chunk of a built-in from its bytes in flash: no session, no copy. */
    int ReadBuiltIn(smp_streamer* ctxt, const BuiltInAsset& built_in, size_t offset);
    /**
     * @brief The length of the READ chunk at @p offset of a file of @p size bytes: what the response and the
     *        transfer buffer have room for, so that every chunk but the last has the same length.
     * @return nullopt when not even one byte fits and some are left.
     */
    std::optional<size_t> GetReadChunkLength(smp_streamer* ctxt, size_t size, size_t offset) const;
    /**
     * @brief Encodes a READ response: `off`, `len` at offset 0, the chunk, `crc` when @p crc is given
     *        and `growing: true` when @p is_growing.
     */
    static int EncodeReadChunk(
        smp_streamer* ctxt,
        size_t offset,
        size_t size,
        std::span<const uint8_t> chunk,
        std::optional<uint32_t> crc,
        bool is_growing
    );
    /** @brief Answers a STAT of a built-in. */
    static int StatBuiltIn(smp_streamer* ctxt, const BuiltInAsset& built_in);

    int WriteFirstChunk(
        smp_streamer* ctxt,
        uint32_t kind,
        std::string_view name,
        uint32_t length,
        uint32_t crc,
        bool has_token,
        uint32_t token,
        std::span<const uint8_t> chunk
    );
    int WriteNextChunk(
        smp_streamer* ctxt,
        uint32_t kind,
        std::string_view name,
        uint32_t offset,
        bool has_token,
        uint32_t token,
        std::span<const uint8_t> chunk
    );
    /**
     * @brief Appends the chunk that comes next to the open upload, and stores the file when it is the
     *        last. The upload is aborted whenever this fails, or throws.
     */
    int AcceptChunk(
        smp_streamer* ctxt,
        const std::shared_ptr<const AssetProvider>& provider,
        uint32_t offset,
        std::span<const uint8_t> chunk,
        uint32_t chunk_crc
    );
    /** @brief Checks and stores the upload that has all its data; ends it either way. */
    int FinishUpload(
        smp_streamer* ctxt,
        const AssetProvider& provider,
        uint32_t offset,
        size_t chunk_length,
        uint32_t chunk_crc
    );
    static int RespondToWrite(smp_streamer* ctxt, size_t offset, uint32_t token);

    /** @param extra_key Sent with @p extra_value next to the error, unless empty. */
    static int Fail(smp_streamer* ctxt, Error error, std::string_view extra_key = {}, uint32_t extra_value = 0);
    /** @brief Answers with @p error and @p message as `msg`, the reason a client can show. */
    static int Fail(smp_streamer* ctxt, Error error, const std::string& message);
    /** @brief Maps a negative errno of the asset store to a group error. */
    static Error ToError(int rc);

    std::shared_ptr<const AssetProvider> FindProvider(uint32_t kind) const;
    /**
     * @brief Resolves the provider of @p kind and checks that it allows @p access on @p name.
     * @return OK, or UNKNOWN_KIND, DENIED, BAD_NAME, BUILT_IN or UNAVAILABLE, in that order. A
     *         built-in's name is OK for READ without the volume and BUILT_IN for any other access.
     *         @p provider is set whenever the kind is known.
     */
    Error CheckTarget(
        uint32_t kind,
        std::string_view name,
        AssetAccess access,
        std::shared_ptr<const AssetProvider>& provider
    ) const;

    /**
     * @brief Whether the open read session serves @p name through @p provider, exactly as spelled:
     *        the one a chunk past the first can be read from.
     */
    bool IsReadSessionOf(const std::shared_ptr<const AssetProvider>& provider, std::string_view name) const;
    /**
     * @brief Whether the open read session may be on the file of @p kind and @p name, whichever
     *        provider it was opened through. Names compare ignoring ASCII case, as FAT does: a
     *        session that is closed without need only costs a reopen, an open file that is deleted
     *        corrupts a FAT volume.
     */
    bool MayBeReadSessionOf(AssetKind kind, std::string_view name) const;
    /**
     * @brief Whether the checkpoint is valid, of a growing file, and of @p name of @p provider's kind.
     */
    bool IsGrowingCheckpointOf(const std::shared_ptr<const AssetProvider>& provider, std::string_view name) const;
    /**
     * @brief A file that is no longer growing has had its header rewritten by the writer on closing: drops the
     *        read session or the checkpoint of it that knew it as growing, so that neither is continued.
     * @return Whether a session or a checkpoint was dropped.
     */
    bool DropStaleGrowingState(const std::shared_ptr<const AssetProvider>& provider, std::string_view name);
    /**
     * @brief The CRC that the open read session, else the checkpoint, of the growing file @p name already covers
     *        up to exactly @p synced bytes of generation @p generation; nothing when neither does.
     */
    std::optional<uint32_t> GrowingCrc(
        const std::shared_ptr<const AssetProvider>& provider,
        std::string_view name,
        uint64_t generation,
        size_t synced
    ) const;
    /**
     * @brief Opens the read session on @p name, closing the one that is open.
     * @param use_checkpoint Start the CRC from the checkpoint of this file, when there is one.
     * @param growing_size The provider's size of the file when it is growing, else nothing. A growing
     *        session takes a growing checkpoint whose CRC ends within the readable size (the smaller
     *        of the file's size and this); a session that is not growing never takes one.
     * @throws Whatever the provider's is_in_use throws, with no session open.
     */
    Error OpenReadSession(
        const std::shared_ptr<const AssetProvider>& provider,
        std::string_view name,
        bool use_checkpoint,
        std::optional<uint64_t> growing_size
    );
    /**
     * @brief Opens the file of the read session again, so that the reader sees the size the file has
     *        now. The CRC and its end are kept.
     */
    Error ReopenReader();
    /** @brief Closes the read session, if open, and keeps no checkpoint of it nor of the file. */
    void DropReadSession();
    /** @brief Reads [crc_end, @p offset) of the open file into the running CRC. */
    Error ExtendReadCrc(size_t offset);
    /** @brief Closes the read session, if open, and keeps its CRC as the checkpoint. Never throws. */
    void CloseReadSession();
    /** @brief Forgets what a session knew; its reader is closed already. */
    void ResetReadSession();
    /** @brief Forgets the checkpoint if it may be of the file of @p kind and @p name (ASCII case ignored). */
    void InvalidateCheckpoint(AssetKind kind, std::string_view name);

    /** @brief Whether the upload is the one @p token, @p kind and @p name name. */
    bool IsUploadOf(uint32_t kind, std::string_view name, bool has_token, uint32_t token) const;
    /** @brief Whether a first chunk is the open upload's own, sent again. */
    bool IsFirstChunkRepeat(
        uint32_t kind,
        std::string_view name,
        size_t length,
        uint32_t crc,
        size_t chunk_length,
        uint32_t chunk_crc
    ) const;
    /**
     * @brief Whether a first chunk, sent without a token, is the file of one chunk that was stored
     *        last, sent again in time, and the file is there still.
     */
    bool IsStoredFirstChunkRepeat(
        const AssetProvider& provider,
        std::string_view name,
        size_t length,
        uint32_t crc,
        size_t chunk_length,
        uint32_t chunk_crc
    ) const;
    /** @brief Whether a chunk is the last chunk of the upload that was stored last, sent again in time. */
    bool IsLastChunkRepeat(
        uint32_t kind,
        std::string_view name,
        bool has_token,
        uint32_t token,
        uint32_t offset,
        size_t chunk_length,
        uint32_t chunk_crc
    ) const;
    /** @brief Forgets the upload stored last if it may be of the file of @p kind and @p name (ASCII case ignored). */
    void InvalidateLastCommit(AssetKind kind, std::string_view name);
    /** @brief Deletes the staged file of the open upload, if any, and forgets the upload. */
    void AbortUpload();
    /** @brief Forgets the upload; its writer is closed already. */
    void ResetUpload();
    /** @brief Aborts the upload if it was idle for the session timeout. */
    void ExpireUpload(int64_t now_ms);
    /** @return The time until the first open session expires; INT64_MAX when none is open. */
    int64_t GetIdleDelayMs(int64_t now_ms) const;
    static Error ToWriteError(int rc);

    void OnActivity();

    static int TranslateError(uint16_t error);

public:
    /**
     * @param assets_manager The registry of the kinds to serve; may be empty, and kinds may come
     *        and go while the group is served.
     * @param config_work_queue_thread Runs the requests, as it runs the other configuration work.
     */
    AssetsMgmtGroup(
        std::shared_ptr<AssetsManager> assets_manager,
        std::shared_ptr<WorkQueueThread> config_work_queue_thread
    );
    ~AssetsMgmtGroup();
    AssetsMgmtGroup(const AssetsMgmtGroup&) = delete;
    AssetsMgmtGroup& operator=(const AssetsMgmtGroup&) = delete;
    AssetsMgmtGroup(AssetsMgmtGroup&&) = delete;
    AssetsMgmtGroup& operator=(AssetsMgmtGroup&&) = delete;

    /**
     * @brief Creates the work queue tasks and the transfer buffer, and deletes staged files a power
     *        loss left on the registered kinds' volumes. Needs a running work queue. Call before
     *        Register().
     */
    bool Initialize();
};

} // namespace eerie_leap::subsys::assets::smp
