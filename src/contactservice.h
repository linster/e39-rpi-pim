#pragma once

#include "contactstore.h"
#include "e39pim_api/v1/contacts.grpc.pb.h"
#include "qtcall.h"

#include <QObject>
#include <QSet>
#include <QTimer>

#include <set>

namespace e39pim {

// ContactService (contacts.proto), on top of ContactStore.
class ContactService final : public QObject, public v1::ContactService::CallbackService
{
    Q_OBJECT

public:
    explicit ContactService(ContactStore &store, bool readOnly = false, QObject *parent = nullptr);

    grpc::ServerUnaryReactor *ListAddressBooks(grpc::CallbackServerContext *context,
                                               const v1::ListAddressBooksRequest *request,
                                               v1::ListAddressBooksResponse *response) override;
    grpc::ServerUnaryReactor *ListContacts(grpc::CallbackServerContext *context,
                                           const v1::ListContactsRequest *request,
                                           v1::ListContactsResponse *response) override;
    grpc::ServerUnaryReactor *GetContact(grpc::CallbackServerContext *context,
                                         const v1::GetContactRequest *request,
                                         v1::Contact *response) override;
    grpc::ServerUnaryReactor *SearchContacts(grpc::CallbackServerContext *context,
                                             const v1::SearchContactsRequest *request,
                                             v1::ListContactsResponse *response) override;
    grpc::ServerUnaryReactor *FindByPhoneNumber(grpc::CallbackServerContext *context,
                                                const v1::FindByPhoneNumberRequest *request,
                                                v1::FindByPhoneNumberResponse *response) override;
    grpc::ServerUnaryReactor *GetContactPhoto(grpc::CallbackServerContext *context,
                                              const v1::GetContactPhotoRequest *request,
                                              v1::ContactPhoto *response) override;
    grpc::ServerUnaryReactor *CreateContact(grpc::CallbackServerContext *context,
                                            const v1::CreateContactRequest *request,
                                            v1::Contact *response) override;
    grpc::ServerUnaryReactor *UpdateContact(grpc::CallbackServerContext *context,
                                            const v1::UpdateContactRequest *request,
                                            v1::Contact *response) override;
    grpc::ServerUnaryReactor *DeleteContact(grpc::CallbackServerContext *context,
                                            const v1::DeleteContactRequest *request,
                                            google::protobuf::Empty *response) override;
    grpc::ServerWriteReactor<v1::ContactNotice> *WatchContacts(grpc::CallbackServerContext *context,
                                                              const v1::WatchContactsRequest *request) override;

private:
    // Runs f once the store is loaded (or finishes the call with the error).
    void whenLoaded(UnaryCall call, std::function<void()> f);
    void queueNotice();
    void flushNotices();

    ContactStore &m_store;
    bool m_readOnly = false;
    std::set<StreamWriter<v1::ContactNotice> *> m_watchers;
    QTimer m_coalesce;
    bool m_addressBooksChanged = false;
    QSet<qint64> m_contactsChanged;
};

} // namespace e39pim
