#pragma once

#include "calendarstore.h"
#include "e39pim_api/v1/todo.grpc.pb.h"
#include "incidenceedit.h"
#include "qtcall.h"

#include <QObject>

namespace e39pim {

// TodoService: to-dos (todo.proto). Change notices for to-dos come on
// CalendarService.WatchChanges.
class TodoService final : public QObject, public v1::TodoService::CallbackService
{
    Q_OBJECT

public:
    explicit TodoService(CalendarStore &store, bool readOnly = false, QObject *parent = nullptr);

    grpc::ServerUnaryReactor *ListTodos(grpc::CallbackServerContext *context,
                                        const v1::ListTodosRequest *request,
                                        v1::ListTodosResponse *response) override;
    grpc::ServerUnaryReactor *CreateTodo(grpc::CallbackServerContext *context,
                                         const v1::CreateTodoRequest *request,
                                         v1::Todo *response) override;
    grpc::ServerUnaryReactor *UpdateTodo(grpc::CallbackServerContext *context,
                                         const v1::UpdateTodoRequest *request,
                                         v1::Todo *response) override;
    grpc::ServerUnaryReactor *SetTodoCompleted(grpc::CallbackServerContext *context,
                                               const v1::SetTodoCompletedRequest *request,
                                               v1::Todo *response) override;
    grpc::ServerUnaryReactor *DeleteTodo(grpc::CallbackServerContext *context,
                                         const v1::DeleteTodoRequest *request,
                                         google::protobuf::Empty *response) override;

private:
    void listTodos(const v1::ListTodosRequest *request, v1::ListTodosResponse *response, UnaryCall call);
    void createTodo(const v1::CreateTodoRequest *request, v1::Todo *response, UnaryCall call);
    // UpdateTodo and SetTodoCompleted: change `fields` of the to-do from `in`.
    void changeTodo(const std::string &todoId, qint64 revision, const v1::Todo &in, const TodoFields &fields, v1::Todo *response, UnaryCall call);
    void deleteTodo(const v1::DeleteTodoRequest *request, UnaryCall call);

    CalendarStore &m_store;
    bool m_readOnly = false;
};

} // namespace e39pim
