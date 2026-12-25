#include "al/io/al_SerialIO.hpp"

#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>
#include <utility>

#include "al/system/al_Time.hpp"

using namespace al;

bool SerialIO::open(std::string port, unsigned long baud, uint32_t granularity)
{
  if (mReaderThread || mWriterThread) {
    std::cerr << "[SerialIO] ERROR on init: Call close() before restarting "
                 "serial device."
              << std::endl;
    return false;
  }

  mGranularity = granularity;

  try {
    serialPort = std::make_unique<serial::Serial>(
        port, baud, serial::Timeout::simpleTimeout(granularity));
  }
  catch (const std::exception& e) {
    std::cerr << "[SerialIO] ERROR on init: " << e.what() << std::endl;
    return false;
  }

  if (!serialPort->isOpen()) {
    std::cerr << "[SerialIO] ERROR on open: Port " << port
              << " could not be opened" << std::endl;
    return false;
  }

  // Wait a bit for serial device to setup
  al::wait(0.5);

  mWorkerFailed = false;
  return startWorkers();
}

bool SerialIO::startWorkers()
{
  std::unique_lock<std::mutex> lock(mWriteMutex);
  mRunning = true;
  try {
    mWriterThread =
        std::make_unique<std::thread>(&SerialIO::writeFunction, this);
    mReaderThread =
        std::make_unique<std::thread>(&SerialIO::readFunction, this);
  }
  catch (const std::exception& e) {
    mRunning = false;
    lock.unlock();
    close();
    std::cerr << "[SerialIO] ERROR on thread creation: " << e.what()
              << std::endl;
    return false;
  }
  return true;
}

void SerialIO::stop()
{
  {
    std::lock_guard<std::mutex> lock(mWriteMutex);
    mRunning = false;
  }
  mWriteCondition.notify_all();
}

void SerialIO::stopWorkers()
{
  stop();
  if (mReaderThread) {
    mReaderThread->join();
    mReaderThread = nullptr;
  }
  if (mWriterThread) {
    mWriterThread->join();
    mWriterThread = nullptr;
  }
}

void SerialIO::close()
{
  stopWorkers();
  {
    std::lock_guard<std::mutex> lock(mRingBufferMutex);
    mRingBuffer.clear();
    mLineBuffer.clear();
  }
  serialPort.reset();
}

bool SerialIO::flush()
{
  {
    std::lock_guard<std::mutex> lock(mWriteMutex);
    if (!mRunning) {
      std::cerr << "[SerialIO] ERROR on flush: Serial connection not running"
                << std::endl;
      return false;
    }
    mRunning = false;
  }
  stopWorkers();
  if (mWorkerFailed) {
    close();
    std::cerr << "[SerialIO] ERROR on flush: Serial worker failed"
              << std::endl;
    return false;
  }

  try {
    serialPort->flushInput();
    serialPort->flushOutput();
  }
  catch (const std::exception& e) {
    close();
    std::cerr << "[SerialIO] ERROR on flush: " << e.what() << std::endl;
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(mRingBufferMutex);
    mRingBuffer.clear();
    mLineBuffer.clear();
  }
  return startWorkers();
}

std::vector<std::string> SerialIO::read()
{
  std::vector<std::string> lines;
  const unsigned int bufferSize = 4096;
  char buffer[bufferSize];

  std::lock_guard<std::mutex> lock(mRingBufferMutex);
  size_t count = mRingBuffer.read(buffer, bufferSize - 1);
  while (count > 0) {
    buffer[count] = '\0';
    size_t start = 0;
    size_t nullPos = 0;
    while (nullPos < count) {
      if (buffer[nullPos] == '\n' || buffer[nullPos] == '\r') {
        buffer[nullPos] = '\0';
        char* thisLine = buffer + start;
        mLineBuffer += std::string(thisLine);
        if (mLineBuffer.size() > 0) {
          lines.push_back(mLineBuffer);
          mLineBuffer.clear();
        }
        start = nullPos + 1;
      }
      nullPos++;
    }
    if (start < count) {
      char* thisLine = buffer + start;
      mLineBuffer += std::string(thisLine);
    }
    count = mRingBuffer.read(buffer, bufferSize - 1);
  }
  return lines;
}

void SerialIO::readFunction()
{
  const unsigned int bufferSize = 4096;
  uint8_t buffer[bufferSize];
  while (mRunning) {
    auto nextTime = std::chrono::high_resolution_clock::now() +
                    std::chrono::milliseconds(mGranularity);
    try {
      size_t count = serialPort->read(buffer, bufferSize);
      size_t stored;
      {
        std::lock_guard<std::mutex> lock(mRingBufferMutex);
        stored = mRingBuffer.write(reinterpret_cast<char*>(buffer), count);
      }
      if (stored != count) {
        mWorkerFailed = true;
        std::cerr << "[SerialIO] ERROR on read: Read buffer overflow."
                  << std::endl;
        stop();
        break;
      }
      onInput(buffer, count);
      std::this_thread::sleep_until(nextTime);
    }
    catch (const std::exception& e) {
      mWorkerFailed = true;
      stop();
      std::cerr << "[SerialIO] ERROR on read: " << e.what() << std::endl;
    }
  }
}

std::future<SerialIO::WriteResult> SerialIO::write(std::string data)
{
  WriteRequest request{std::move(data), {}};
  auto result = request.completion.get_future();
  {
    std::lock_guard<std::mutex> lock(mWriteMutex);
    if (!mRunning) {
      std::cerr << "[SerialIO] ERROR on write: Serial connection not running"
                << std::endl;
      request.completion.set_value({0, SerialIO::WriteError::Disconnected});
      return result;
    }
    if (mWriteQueue.size() >= 64) {
      std::cerr << "[SerialIO] ERROR on write: Write queue is full"
                << std::endl;
      request.completion.set_value({0, SerialIO::WriteError::QueueFull});
      return result;
    }
    mWriteQueue.push_back(std::move(request));
  }
  mWriteCondition.notify_one();
  return result;
}

void SerialIO::writeFunction()
{
  for (;;) {
    WriteRequest request;
    bool running;
    {
      std::unique_lock<std::mutex> lock(mWriteMutex);
      mWriteCondition.wait(
          lock, [this] { return !mRunning || !mWriteQueue.empty(); });
      if (mWriteQueue.empty()) return;
      request = std::move(mWriteQueue.front());
      mWriteQueue.pop_front();
      running = mRunning;
    }

    if (!running) {
      request.completion.set_value({0, SerialIO::WriteError::Cancelled});
      std::cerr << "[SerialIO] ERROR on write: Write request cancelled."
                << std::endl;
      continue;
    }

    WriteResult result{0, SerialIO::WriteError::None};
    try {
      result.bytesWritten = serialPort->write(request.data);
      if (result.bytesWritten != request.data.size()) {
        result.error = SerialIO::WriteError::Incomplete;
        std::cerr << "[SerialIO] ERROR on write: Incomplete write."
                  << std::endl;
      }
    }
    catch (const std::exception& e) {
      result.error = SerialIO::WriteError::Failed;
      std::cerr << "[SerialIO] Write failed: " << e.what() << std::endl;
    }

    if (result.error != SerialIO::WriteError::None) {
      mWorkerFailed = true;
      stop();
    }
    request.completion.set_value(std::move(result));
  }
}
