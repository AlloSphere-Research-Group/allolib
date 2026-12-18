#include "al/io/al_SerialIO.hpp"

#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>
#include <system_error>
#include <utility>

#include "al/system/al_Time.hpp"

using namespace al;

bool SerialIO::init(std::string port, unsigned long baud, uint32_t granularity)
{
  if (mReaderThread || mWriterThread) {
    std::cerr << "[SerialIO] ERROR: Call cleanup() before restarting serial "
                 "device."
              << std::endl;
    return false;
  }
  mGranularity = granularity;
  try {
    serialPort = std::make_unique<serial::Serial>(
        port, baud, serial::Timeout::simpleTimeout(granularity));
  }
  catch (const serial::IOException& /*e*/) {
    std::cerr << "[SerialIO] ERROR: Can't open port " << port << std::endl;
    return false;
  }

  if (!serialPort->isOpen()) {
    std::cerr << "[SerialIO] ERROR: Port " << port << " could not be opened"
              << std::endl;
    return false;
  }

  // Wait a bit for serial device to setup
  al::wait(0.5);
  // Flush buffers
  serialPort->flush();
  std::string workerError;
  bool workerFailed = false;
  {
    std::lock_guard<std::mutex> lock(mWriteMutex);
    mRunning = true;
    try {
      mWriterThread =
          std::make_unique<std::thread>(&SerialIO::writeFunction, this);
      mReaderThread =
          std::make_unique<std::thread>(&SerialIO::readFunction, this);
    }
    catch (const std::system_error& e) {
      mRunning = false;
      workerFailed = true;
      workerError = e.what();
    }
  }
  if (workerFailed) {
    std::cerr << "[SerialIO] ERROR: Can't start serial worker: " << workerError
              << std::endl;
    cleanup();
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

void SerialIO::cleanup()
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
  {
    std::lock_guard<std::mutex> lock(mRingBufferMutex);
    mRingBuffer.clear();
    mLineBuffer.clear();
  }
  serialPort.reset();
}

std::vector<std::string> SerialIO::getLines()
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

std::future<SerialIO::WriteResult> SerialIO::write(std::string data)
{
  WriteRequest request{std::move(data), {}};
  auto result = request.completion.get_future();
  {
    std::lock_guard<std::mutex> lock(mWriteMutex);
    if (!mRunning) {
      request.completion.set_value(
          {0, "[SerialIO] Serial connection not running"});
      return result;
    }
    if (mWriteQueue.size() >= 64) {
      request.completion.set_value(
          {0, "[SerialIO] Serial write queue is full"});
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
      request.completion.set_value({0, "[SerialIO] Serial write cancelled"});
      continue;
    }

    WriteResult result{0, ""};
    try {
      result.bytesWritten = serialPort->write(request.data);
      if (result.bytesWritten != request.data.size()) {
        result.error = "[SerialIO] Serial write was incomplete";
      }
    }
    catch (const serial::IOException& e) {
      result.error = std::string("[SerialIO] ") + e.what();
    }
    catch (const serial::PortNotOpenedException& e) {
      result.error = std::string("[SerialIO] ") + e.what();
    }
    catch (const serial::SerialException& e) {
      result.error = std::string("[SerialIO] ") + e.what();
    }
    if (!result.error.empty()) stop();
    request.completion.set_value(std::move(result));
  }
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
        std::cerr << "[SerialIO] ERROR: Serial input buffer overflow."
                  << std::endl;
        stop();
        break;
      }
      onInput(buffer, count);
      std::this_thread::sleep_until(nextTime);
    }
    catch (const serial::PortNotOpenedException& /*e*/) {
      stop();
      std::cerr
          << "[SerialIO] ERROR: Port not opened exception. Closing serial "
             "device. "
             "Call cleanup() before restarting."
          << std::endl;
    }
    catch (const serial::IOException& /*e*/) {
      stop();
      std::cerr
          << "[SerialIO] ERROR: Port IO exception. Closing serial device. "
             "Call "
             "cleanup() before restarting."
          << std::endl;
    }
    catch (const serial::SerialException& e) {
      stop();
      std::cerr << "[SerialIO] ERROR: Serial read failed: " << e.what()
                << ". Call cleanup() before restarting." << std::endl;
    }
  }
}
