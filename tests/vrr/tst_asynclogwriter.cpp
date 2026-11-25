#include "diagnostics/asynclogwriter.h"

#include <QtDebug>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

namespace {
int failures = 0;

void check(bool condition, const char* description)
{
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", description);
        ++failures;
    }
}

std::mutex writtenLock;
std::vector<QString> written;
std::vector<bool> writtenNormal;
std::vector<QString> stderrMessages;
std::atomic<int> slowWrites{0};
std::atomic<bool> warnWhileWriting{false};
thread_local bool writingLog = false;

void resetWritten()
{
    std::lock_guard lock(writtenLock);
    written.clear();
    writtenNormal.clear();
    stderrMessages.clear();
}

size_t writtenCount()
{
    std::lock_guard lock(writtenLock);
    return written.size();
}

// Stands in for main.cpp's writeLogMessage().
void writeMessage(const QString& message, bool normalOutput)
{
    writingLog = true;
    if (slowWrites.load() > 0) {
        --slowWrites;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (warnWhileWriting.exchange(false)) {
        // As Qt does when a log write fails
        qWarning("writer warning");
    }
    {
        std::lock_guard lock(writtenLock);
        written.push_back(message);
        writtenNormal.push_back(normalOutput);
    }
    writingLog = false;
}

AsyncLogWriter* activeWriter = nullptr;

// Stands in for main.cpp's logToLoggerStream(): a warning raised while
// writing must reach stderr instead of re-entering the writer.
void messageHandler(QtMsgType, const QMessageLogContext&, const QString& message)
{
    if (writingLog) {
        stderrMessages.push_back(message);
    }
    else if (activeWriter == nullptr || !activeWriter->enqueue(message, true)) {
        writeMessage(message, true);
    }
}

void testOrder()
{
    resetWritten();
    AsyncLogWriter writer(writeMessage);
    check(writer.start(), "the writer thread starts");
    for (int i = 0; i < 1000; i++) {
        check(writer.enqueue(QString::number(i), (i % 2) == 0), "a started writer accepts messages");
    }
    writer.drain();
    std::lock_guard lock(writtenLock);
    check(written.size() == 1000, "every message is written");
    bool ordered = written.size() == 1000;
    for (size_t i = 0; ordered && i < written.size(); i++) {
        ordered = written[i] == QString::number(int(i)) && writtenNormal[i] == ((i % 2) == 0);
    }
    check(ordered, "messages are written in order with their output flag");
}

void testDrainWaitsForWrite()
{
    resetWritten();
    AsyncLogWriter writer(writeMessage);
    check(writer.start(), "the writer thread starts");
    slowWrites = 1;
    writer.enqueue(QStringLiteral("slow"), true);
    // Let the worker take the message off the queue first
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    writer.drain();
    check(writtenCount() == 1, "drain waits for the message being written");
}

void testShutdownFlush()
{
    resetWritten();
    {
        AsyncLogWriter writer(writeMessage);
        check(writer.start(), "the writer thread starts");
        slowWrites = 1;
        for (int i = 0; i < 100; i++) {
            writer.enqueue(QString::number(i), true);
        }
    }
    check(writtenCount() == 100, "the destructor writes out every queued message");
}

void testNotStarted()
{
    resetWritten();
    AsyncLogWriter writer(writeMessage);
    check(!writer.enqueue(QStringLiteral("early"), true),
          "a writer that never started refuses messages, so the caller writes them directly");
    writer.drain();
    check(writtenCount() == 0, "drain returns at once with nothing queued");
}

void testWriterReentry()
{
    resetWritten();
    AsyncLogWriter writer(writeMessage);
    check(writer.start(), "the writer thread starts");
    activeWriter = &writer;
    QtMessageHandler previous = qInstallMessageHandler(messageHandler);
    warnWhileWriting = true;
    writer.enqueue(QStringLiteral("message"), true);
    writer.drain();
    qInstallMessageHandler(previous);
    activeWriter = nullptr;
    std::lock_guard lock(writtenLock);
    check(written.size() == 1 && written[0] == QStringLiteral("message"),
          "the message that raised the warning is still written");
    check(stderrMessages.size() == 1 && stderrMessages[0] == QStringLiteral("writer warning"),
          "the writer's own warning goes to stderr instead of being dropped");
}
}

int main()
{
    testOrder();
    testDrainWaitsForWrite();
    testShutdownFlush();
    testNotStarted();
    testWriterReentry();

    if (failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("tst_asynclogwriter: all checks passed\n");
    return 0;
}
