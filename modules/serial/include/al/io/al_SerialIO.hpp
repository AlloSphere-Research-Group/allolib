#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <mutex>
#include <thread>

#include "al/types/al_SingleRWRingBuffer.hpp"
#include "serial/serial.h"

namespace al {

/// @defgroup IO I/O

///@brief SerialIO class for asynchronous serial communication with a device.
///@ingroup IO
class SerialIO {
 public:
  /// @brief Initialize the buffer used to pass received bytes to read().
  /// @param ringBufferSize Requested input ring buffer size in bytes.
  /// The ring rounds its storage up to a power of two and reserves one byte.
  /// The default buffer holds up to 255 bytes.
  SerialIO(size_t ringBufferSize = 256) : mRingBuffer(ringBufferSize) {}

  /// @brief Close the connection and join its worker threads.
  ~SerialIO() { close(); }

  /// @brief Outcome of an asynchronous write request.
  enum class WriteError : uint8_t {
    None = 0,     ///< All bytes were written to the serial port.
    Failed,       ///< The serial write threw; bytes transmitted are unknown.
    Incomplete,   ///< The serial write returned fewer bytes than requested.
    Cancelled,    ///< A queued request was cancelled when workers stopped.
    QueueFull,    ///< The request was not queued because the queue was full.
    Disconnected  ///< The request was not queued because SerialIO was stopped.
  };

  /// @brief Serial write outcome, not confirmation of device processing.
  struct WriteResult {
    /// Bytes reported written; for Failed, the actual count is unknown.
    size_t bytesWritten;
    WriteError error;
  };

  /**
   * @brief Open the port and start the reader and writer threads.
   * @param port serial port name
   * @param baud baud rate
   * @param granularity serial read and write timeout in milliseconds; also
   *        used as the reader thread's minimum loop interval.
   * @return true if the port and workers were started successfully.
   *
   * Call close() before reopening, including after a worker stops on an error.
   * The owning thread must serialize calls to open(), close(), and flush().
   */
  bool open(std::string port = "", unsigned long baud = 9600,
            uint32_t granularity = 50);

  /**
   * @brief Stop the workers, join them, and close the port.
   *
   * Queued writes are cancelled; an in-progress write is allowed to finish.
   * This can block while the workers finish. Do not call from onInput().
   * The destructor also calls close().
   */
  void close();

  /**
   * @brief Discard buffered input and output while keeping the port open.
   * @return true if the serial flush calls completed and workers restarted.
   *
   * Queued writes are cancelled; an in-progress write is allowed to finish.
   * Received data buffered by read() is also discarded. New device input can
   * arrive immediately, and bytes already sent cannot be recalled.
   *
   * This can block while the workers finish. Writes submitted while workers
   * are stopped are rejected. Do not call from onInput(); serialize calls
   * with open(), close(), and other flush() calls.
   * A worker failure while stopping, a purge exception, or a worker restart
   * failure closes the port. If already stopped, flush() returns false without
   * closing it. The serial library does not report operating-system errors
   * from its buffer-purge calls.
   */
  bool flush();

  /// @brief Return the worker-running flag, not a physical connection check.
  bool isOpen() { return mRunning.load(); }

  /**
   * @brief Return complete, nonempty lines from the input buffer.
   * @return Lines delimited by CR or LF, without the delimiters.
   *
   * A partial line is retained until a delimiter is received. Call regularly:
   * an input ring buffer overflow stops both workers and discards excess bytes.
   */
  std::vector<std::string> read();

  /**
   * @brief Queue a write without waiting for serial I/O. The future contains
   * a WriteResult with WriteError::None on success, or another WriteError on
   * rejection, cancellation, partial write, or I/O failure.
   *
   * At most 64 writes may be waiting, in addition to one in progress.
   * close() and flush() cancel queued writes and wait for an in-progress write.
   * A failed or incomplete write stops the workers and cancels queued writes.
   * Exception details are logged, not included in the result.
   *
   * @param data string to write to serial port
   * @return future containing WriteResult
   */
  std::future<WriteResult> write(std::string data);

  /**
   * @brief Callback invoked on the reader thread after each serial read.
   *
   * Set before open() and do not replace while workers are running. The count
   * may be zero; the buffer is valid only for the duration of the callback.
   * The callback is not invoked for a read that overflows the input ring.
   * It must not throw, call close() or flush(), or destroy this object.
   */
  std::function<void(uint8_t*, size_t)> onInput = [](uint8_t*, size_t) {};

 private:
  /// @brief Stop reader and writer threads
  void stop();

  /// @brief Start both workers; close the port if thread creation fails.
  bool startWorkers();
  /// @brief Stop and join both workers without closing the port.
  void stopWorkers();

  /// @brief Reader thread function
  void readFunction();

  /// @brief Writer thread function
  void writeFunction();

 private:
  /// @brief WriteRequest struct for queued writes
  struct WriteRequest {
    std::string data;
    std::promise<WriteResult> completion;
  };

  /// @brief Serial port object
  std::unique_ptr<serial::Serial> serialPort;

  /// @brief Ring buffer for received data
  SingleRWRingBuffer mRingBuffer;

  /// @brief Mutex for ring buffer access
  std::mutex mRingBufferMutex;

  /// @brief atomic flag indicating whether the serial connection is running
  std::atomic<bool> mRunning{false};

  /// @brief Records worker errors so flush() does not restart failed workers.
  std::atomic<bool> mWorkerFailed{false};

  /// @brief Reader thread
  std::unique_ptr<std::thread> mReaderThread;

  /// @brief Writer thread
  std::unique_ptr<std::thread> mWriterThread;

  /// @brief Protects the write queue and coordinates worker shutdown.
  std::mutex mWriteMutex;

  /// @brief Condition variable for write operations
  std::condition_variable mWriteCondition;

  /// @brief Queue of write requests
  std::deque<WriteRequest> mWriteQueue;

  /// @brief Holds an incomplete input line between read() calls.
  std::string mLineBuffer;

  /// @brief Granularity for read and write operations in milliseconds
  uint32_t mGranularity;
};

}  // namespace al
