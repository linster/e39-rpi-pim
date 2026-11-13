// Glue between gRPC's callback API and the Qt event loop.
//
// gRPC calls the service methods on its own threads. Akonadi's client
// library may only be used from the Qt (main) thread, so every RPC hands
// its work to the Qt thread and finishes from there, usually when an
// Akonadi job emits result(). Rules:
// - Service methods do nothing but call onQt() / startStream().
// - Everything else (Akonadi, bridge state, the writers below) lives on the
//   Qt thread.
#pragma once

#include <grpcpp/grpcpp.h>

#include <QCoreApplication>
#include <QMetaObject>

#include <deque>
#include <functional>
#include <memory>
#include <utility>

namespace e39pim {

// Runs f on the Qt thread (queued, from any thread). Dropped if the
// application is already gone (shutdown).
template<typename F>
void postToQt(F &&f)
{
    if (auto *app = QCoreApplication::instance()) {
        QMetaObject::invokeMethod(app, std::forward<F>(f), Qt::QueuedConnection);
    }
}

// A unary RPC being answered on the Qt thread. finish() must be called
// exactly once (later calls are ignored); copies share the call.
class UnaryCall
{
public:
    explicit UnaryCall(grpc::ServerUnaryReactor *reactor)
        : m_state(std::make_shared<State>(State{reactor, false}))
    {
    }

    void finish(const grpc::Status &status = grpc::Status::OK) const
    {
        if (m_state->finished) {
            return;
        }
        m_state->finished = true;
        m_state->reactor->Finish(status);
    }

private:
    struct State {
        grpc::ServerUnaryReactor *reactor;
        bool finished;
    };
    std::shared_ptr<State> m_state;
};

// In a unary service method:
//
//   return onQt(context, [this, request, response](UnaryCall call) {
//       ... fill *response ...;
//       call.finish();
//   });
//
// request/response stay valid until finish().
template<typename F>
grpc::ServerUnaryReactor *onQt(grpc::CallbackServerContext *context, F &&f)
{
    auto *reactor = context->DefaultReactor();
    postToQt([reactor, f = std::forward<F>(f)]() mutable {
        f(UnaryCall(reactor));
    });
    return reactor;
}

// A server-streaming RPC (Watch*). Create with startStream(); then, on the
// Qt thread, send() messages and eventually finish(). gRPC owns it: it's
// deleted after the call ends, and onClosed callbacks run then (on the Qt
// thread) so owners can forget it. Never keep a raw pointer past onClosed.
//
// Coalescing writers (snapshots such as statuses and account lists) keep
// only the newest unsent message; others queue every message.
template<typename Msg>
class StreamWriter : public grpc::ServerWriteReactor<Msg>
{
public:
    enum class Mode { QueueAll, Coalesce };

    explicit StreamWriter(Mode mode)
        : m_mode(mode)
    {
    }

    // Qt thread.
    void send(const Msg &msg)
    {
        if (m_finished) {
            return;
        }
        if (m_mode == Mode::Coalesce) {
            m_pending.clear();
        }
        m_pending.push_back(msg);
        writeNext();
    }

    // Qt thread. Ends the stream once queued messages are written.
    void finish(const grpc::Status &status = grpc::Status::OK)
    {
        if (m_finished || m_finishRequested) {
            return;
        }
        m_finishRequested = true;
        m_finishStatus = status;
        writeNext();
    }

    // Qt thread: called when the stream is gone (client left, error, or
    // finished), just before the writer is deleted.
    void onClosed(std::function<void()> f)
    {
        m_onClosed.push_back(std::move(f));
    }

    // gRPC threads below: hand everything to the Qt thread.
    void OnWriteDone(bool ok) override
    {
        postToQt([this, ok] {
            m_writing = false;
            if (!ok) {
                m_pending.clear();
                finishNow(grpc::Status(grpc::StatusCode::UNAVAILABLE, QStringLiteral("write failed").toStdString()));
                return;
            }
            writeNext();
        });
    }

    void OnCancel() override
    {
        postToQt([this] {
            // Finish after a write in flight completes (it fails soon).
            m_pending.clear();
            m_finishRequested = true;
            m_finishStatus = grpc::Status::CANCELLED;
            writeNext();
        });
    }

    void OnDone() override
    {
        // The last callback; posted after any OnWriteDone/OnCancel work.
        postToQt([this] {
            m_finished = true;
            for (auto &f : m_onClosed) {
                f();
            }
            delete this;
        });
    }

private:
    void writeNext()
    {
        if (m_finished || m_writing) {
            return;
        }
        if (!m_pending.empty()) {
            m_current = std::move(m_pending.front());
            m_pending.pop_front();
            m_writing = true;
            this->StartWrite(&m_current);
        } else if (m_finishRequested) {
            finishNow(m_finishStatus);
        }
    }

    void finishNow(const grpc::Status &status)
    {
        if (m_finished) {
            return;
        }
        m_finished = true;
        this->Finish(status);
    }

    const Mode m_mode;
    std::deque<Msg> m_pending;
    Msg m_current;
    bool m_writing = false;
    bool m_finishRequested = false;
    bool m_finished = false;
    grpc::Status m_finishStatus;
    std::vector<std::function<void()>> m_onClosed;
};

// In a server-streaming service method:
//
//   return startStream<Msg>(Mode::Coalesce, [this](StreamWriter<Msg> *w) {
//       hub.add(w);  // on the Qt thread; w->onClosed(...) to remove it
//   });
template<typename Msg, typename F>
grpc::ServerWriteReactor<Msg> *startStream(typename StreamWriter<Msg>::Mode mode, F &&f)
{
    auto *writer = new StreamWriter<Msg>(mode);
    postToQt([writer, f = std::forward<F>(f)]() mutable {
        f(writer);
    });
    return writer;
}

} // namespace e39pim
