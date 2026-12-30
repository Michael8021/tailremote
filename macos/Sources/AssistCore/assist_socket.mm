#include "AssistSocket.h"
#import <Foundation/Foundation.h>
#include <chrono>
#include <condition_variable>
#include <utility>

// The Mac side of windows/assist/AssistSocket.cpp: URLSession also goes through the system's proxy.
namespace tv::assist {

struct RelaySocket::Connection {
    std::mutex mutex;
    std::condition_variable changed;
    bool opened = false;
    bool closed = false;
    NSURLSession* session = nil;
    NSURLSessionWebSocketTask* task = nil;

    void close() {
        {
            std::lock_guard lock(mutex);
            closed = true;
        }
        changed.notify_all();
    }
};

} // namespace tv::assist

@interface TRAssistSocketDelegate : NSObject <NSURLSessionWebSocketDelegate>
- (instancetype)initWithOpen:(dispatch_block_t)open closed:(dispatch_block_t)closed;
@end
@implementation TRAssistSocketDelegate {
    dispatch_block_t _open, _closed;
}
- (instancetype)initWithOpen:(dispatch_block_t)open closed:(dispatch_block_t)closed {
    if ((self = [super init])) {
        _open = [open copy];
        _closed = [closed copy];
    }
    return self;
}
- (void)URLSession:(NSURLSession*)session webSocketTask:(NSURLSessionWebSocketTask*)task didOpenWithProtocol:(NSString*)protocol {
    _open();
}
- (void)URLSession:(NSURLSession*)session webSocketTask:(NSURLSessionWebSocketTask*)task
    didCloseWithCode:(NSURLSessionWebSocketCloseCode)code reason:(NSData*)reason {
    _closed();
}
- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)task didCompleteWithError:(NSError*)error {
    _closed();
}
@end

namespace tv::assist {

bool RelaySocket::open(const Endpoint& endpoint) {
    @autoreleasepool {
        const auto c = std::make_shared<Connection>();
        NSURLSessionConfiguration* config = NSURLSessionConfiguration.ephemeralSessionConfiguration;
        config.timeoutIntervalForRequest = 20;
        config.HTTPAdditionalHeaders = @{@"User-Agent" : @"TailRemote-Assist"};
        config.HTTPCookieStorage = nil;
        const auto delegate = [[TRAssistSocketDelegate alloc]
            initWithOpen:^{
                {
                    std::lock_guard lock(c->mutex);
                    c->opened = true;
                }
                c->changed.notify_all();
            }
            closed:^{ c->close(); }];
        // The session keeps its delegate until close() invalidates it.
        c->session = [NSURLSession sessionWithConfiguration:config delegate:delegate delegateQueue:nil];
        NSURLComponents* url = [NSURLComponents new];
        url.scheme = endpoint.secure ? @"wss" : @"ws";
        url.host = @(endpoint.host.c_str());
        url.port = @(endpoint.port);
        url.path = @"/assist/agent";
        c->task = [c->session webSocketTaskWithURL:url.URL];
        c->task.maximumMessageSize = kMaxMessage;
        {
            std::lock_guard lock(mutex_);
            connection_ = c;
        }
        [c->task resume];
        std::unique_lock lock(c->mutex);
        c->changed.wait_for(lock, std::chrono::seconds(20), [&] { return c->opened || c->closed; });
        return c->opened && !c->closed;
    }
}

std::shared_ptr<RelaySocket::Connection> RelaySocket::connection() {
    std::lock_guard lock(mutex_);
    return connection_;
}

RelaySocket::Message RelaySocket::receive(std::string& message) {
    @autoreleasepool {
        const auto c = connection();
        if (!c) return Message::None;
        struct Result {
            bool done = false;
            Message kind = Message::None;
            std::string data;
        };
        const auto result = std::make_shared<Result>();
        [c->task receiveMessageWithCompletionHandler:^(NSURLSessionWebSocketMessage* received, NSError* error) {
            {
                std::lock_guard lock(c->mutex);
                if (received && !error) {
                    const bool text = received.type == NSURLSessionWebSocketMessageTypeString;
                    NSData* data = text ? [received.string dataUsingEncoding:NSUTF8StringEncoding] : received.data;
                    result->data.assign(static_cast<const char*>(data.bytes), data.length);
                    result->kind = text ? Message::Text : Message::Binary;
                }
                result->done = true;
            }
            c->changed.notify_all();
        }];
        std::unique_lock lock(c->mutex);
        // What arrived before the end still counts.
        c->changed.wait(lock, [&] { return result->done || c->closed; });
        message = std::move(result->data);
        return std::exchange(result->kind, Message::None);
    }
}

bool RelaySocket::send(const char* data, size_t size, bool text) {
    @autoreleasepool {
        std::lock_guard sendLock(sendMutex_);
        const auto c = connection();
        if (!c) return false;
        NSData* bytes = [NSData dataWithBytes:data length:size];
        NSURLSessionWebSocketMessage* message =
            text ? [[NSURLSessionWebSocketMessage alloc] initWithString:[[NSString alloc] initWithData:bytes encoding:NSUTF8StringEncoding]]
                 : [[NSURLSessionWebSocketMessage alloc] initWithData:bytes];
        struct Result { bool done = false, sent = false; };
        const auto result = std::make_shared<Result>();
        [c->task sendMessage:message completionHandler:^(NSError* error) {
            {
                std::lock_guard lock(c->mutex);
                result->done = true;
                result->sent = error == nil;
            }
            c->changed.notify_all();
        }];
        // Waiting keeps what is on its way short, and lets a full link slow the sender down.
        std::unique_lock lock(c->mutex);
        c->changed.wait(lock, [&] { return result->done || c->closed; });
        return result->sent;
    }
}

void RelaySocket::close() {
    std::shared_ptr<Connection> c;
    {
        std::lock_guard lock(mutex_);
        c = std::exchange(connection_, nullptr);
    }
    if (!c) return;
    c->close();
    @autoreleasepool {
        [c->task cancelWithCloseCode:NSURLSessionWebSocketCloseCodeNormalClosure reason:nil];
        [c->session finishTasksAndInvalidate];
    }
}

} // namespace tv::assist
