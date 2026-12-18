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

/**
 * @brief SerialIO class for asynchronous serial communication with a device.
 * @ingroup IO
 */
class SerialIO {
 public:
  SerialIO(size_t ringBufferSize = 256) : mRingBuffer(ringBufferSize) {}

  struct WriteResult {
    size_t bytesWritten;
    std::string error;
  };

  /**
   * @brief initialize serial port and reader and writer threads. owning thread
   * must call cleanup() before exiting.
   * @param port serial port name
   * @param baud baud rate
   * @param granularity serial read and write timeout in milliseconds; also
   *        used as the reader thread's minimum loop interval.
   * @return true if port was opened succesfully
   */
  bool init(std::string port = "", unsigned long baud = 9600,
            uint32_t granularity = 50);

  /**
   * @brief Closes serial port and reader and writer threads. should be called
   * after init() from the owning thread.
   */
  void cleanup();

  /// @brief check if serial port is open and reader and writer threads are
  /// running
  bool isOpen() { return mRunning.load(); }

  /**
   * @brief getLines received from serial port and remove them from input buffer
   * @return vector of lines that have been received
   */
  std::vector<std::string> getLines();

  /**
   * @brief Queue a write without waiting for serial I/O. The future contains
   * the number of bytes written and an empty error on success, or an error on
   * rejection, cancellation, partial write, or I/O failure. An exception may
   * leave the number of bytes actually transmitted unknown. A successful
   * write does not confirm that the device processed the command.
   *
   * At most 64 writes may be waiting, in addition to one in progress.
   * cleanup() cancels queued writes and waits for an in-progress write.
   *
   * @param data string to write to serial port
   * @return future containing WriteResult
   */
  std::future<WriteResult> write(std::string data);

  /**
   * @brief Set before init(). Callback from reader thread when data is received
   * from the serial port.
   * @param callback function to be called with the received data
   */
  std::function<void(uint8_t*, size_t)> onInput = [](uint8_t*, size_t) {};

 private:
  /// @brief Stop reader and writer threads
  void stop();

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

  /// @brief Reader thread
  std::unique_ptr<std::thread> mReaderThread;

  /// @brief Writer thread
  std::unique_ptr<std::thread> mWriterThread;

  /// @brief Mutex for write operations
  std::mutex mWriteMutex;

  /// @brief Condition variable for write operations
  std::condition_variable mWriteCondition;

  /// @brief Queue of write requests
  std::deque<WriteRequest> mWriteQueue;

  /// @brief Buffer for incoming data
  std::string mLineBuffer;

  /// @brief Granularity for read and write operations in milliseconds
  uint32_t mGranularity;
};

}  // namespace al
