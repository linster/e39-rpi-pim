#include "contactservice.h"

#include "akonadiutil.h"
#include "contacts.h"

#include <QBuffer>
#include <QRegularExpression>
#include <QImage>

namespace e39pim {

namespace {

// Changes come in bursts (a sync): one notice per address book.
constexpr int CoalesceMs = 250;
constexpr int DefaultPageSize = 100;
constexpr int DefaultSearchLimit = 50;
constexpr int MaxPageSize = 500;
constexpr int DefaultPhotoSize = 128;
constexpr int MinPhotoSize = 16;
constexpr int MaxPhotoSize = 1024;

grpc::Status noContact(const std::string &id)
{
    return notFound(QStringLiteral("No contact %1").arg(QString::fromStdString(id)));
}

// The address book an ID names, or an error ("" = all: nullopt, OK).
grpc::Status addressBookFilter(const ContactStore &store, const std::string &id, std::optional<qint64> *out)
{
    if (id.empty()) {
        *out = std::nullopt;
        return grpc::Status::OK;
    }
    const auto book = fromApiId(id);
    if (!book || !store.addressBook(*book)) {
        return notFound(QStringLiteral("No address book %1").arg(QString::fromStdString(id)));
    }
    *out = *book;
    return grpc::Status::OK;
}

} // namespace

ContactService::ContactService(ContactStore &store, bool readOnly, QObject *parent)
    : QObject(parent)
    , m_store(store)
    , m_readOnly(readOnly)
{
    m_coalesce.setSingleShot(true);
    m_coalesce.setInterval(CoalesceMs);
    connect(&m_coalesce, &QTimer::timeout, this, &ContactService::flushNotices);
    connect(&m_store, &ContactStore::addressBooksChanged, this, [this] {
        m_addressBooksChanged = true;
        queueNotice();
    });
    connect(&m_store, &ContactStore::contactsChanged, this, [this](qint64 book) {
        m_contactsChanged.insert(book);
        queueNotice();
    });
}

void ContactService::whenLoaded(UnaryCall call, std::function<void()> f)
{
    if (auto status = akonadiAvailable(); !status.ok()) {
        call.finish(status);
        return;
    }
    m_store.load([call, f = std::move(f)](grpc::Status status) {
        if (!status.ok()) {
            call.finish(status);
            return;
        }
        f();
    });
}

grpc::ServerUnaryReactor *ContactService::ListAddressBooks(grpc::CallbackServerContext *context,
                                                           const v1::ListAddressBooksRequest * /*request*/,
                                                           v1::ListAddressBooksResponse *response)
{
    return onQt(context, [this, response](UnaryCall call) {
        whenLoaded(call, [this, response, call] {
            for (const auto &book : m_store.addressBooks()) {
                auto *out = response->add_address_books();
                *out = book;
                if (m_readOnly) {
                    out->set_read_only(true);
                }
            }
            call.finish();
        });
    });
}

grpc::ServerUnaryReactor *ContactService::ListContacts(grpc::CallbackServerContext *context,
                                                       const v1::ListContactsRequest *request,
                                                       v1::ListContactsResponse *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        if (request->page_size() < 0 || request->page_size() > MaxPageSize) {
            call.finish(invalidArgument(QStringLiteral("page_size must be 0 .. %1").arg(MaxPageSize)));
            return;
        }
        qint64 offset = 0;
        if (!request->page_token().empty()) {
            const auto token = fromApiId(request->page_token());
            if (!token || *token < 0) {
                call.finish(invalidArgument(QStringLiteral("Not a page token from ListContacts")));
                return;
            }
            offset = *token;
        }
        whenLoaded(call, [this, request, response, call, offset] {
            std::optional<qint64> book;
            if (auto status = addressBookFilter(m_store, request->address_book_id(), &book); !status.ok()) {
                call.finish(status);
                return;
            }
            const auto all = m_store.sorted(book);
            const int size = request->page_size() == 0 ? DefaultPageSize : request->page_size();
            for (qint64 i = offset; i < all.size() && response->contacts_size() < size; ++i) {
                *response->add_contacts() = all[i]->contact.summary();
            }
            response->set_total_count(all.size());
            if (offset + response->contacts_size() < all.size()) {
                response->set_next_page_token(toApiId(offset + response->contacts_size()));
            }
            call.finish();
        });
    });
}

grpc::ServerUnaryReactor *ContactService::GetContact(grpc::CallbackServerContext *context,
                                                     const v1::GetContactRequest *request,
                                                     v1::Contact *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        whenLoaded(call, [this, request, response, call] {
            const auto id = fromApiId(request->contact_id());
            const auto *entry = id ? m_store.contact(*id) : nullptr;
            if (!entry) {
                call.finish(noContact(request->contact_id()));
                return;
            }
            *response = entry->contact;
            call.finish();
        });
    });
}

grpc::ServerUnaryReactor *ContactService::SearchContacts(grpc::CallbackServerContext *context,
                                                         const v1::SearchContactsRequest *request,
                                                         v1::ListContactsResponse *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        const QString text = QString::fromStdString(request->text()).simplified();
        if (text.isEmpty()) {
            call.finish(invalidArgument(QStringLiteral("Nothing to search for")));
            return;
        }
        if (request->limit() < 0 || request->limit() > MaxPageSize) {
            call.finish(invalidArgument(QStringLiteral("limit must be 0 .. %1").arg(MaxPageSize)));
            return;
        }
        whenLoaded(call, [this, request, response, call, text] {
            std::optional<qint64> book;
            if (auto status = addressBookFilter(m_store, request->address_book_id(), &book); !status.ok()) {
                call.finish(status);
                return;
            }
            const QString folded = contacts::fold(text);
            // Digits only if the text is a number ("306 555"), not a name
            // with a digit in it.
            const QString digits = text.contains(QRegularExpression(QStringLiteral("[^0-9 ()+.\\-]")))
                ? QString()
                : phone::Numbers::digits(text);
            const int limit = request->limit() == 0 ? DefaultSearchLimit : request->limit();
            qint64 total = 0;
            for (const auto *entry : m_store.sorted(book)) {
                if (contacts::matches(entry->contact, folded, digits)) {
                    if (response->contacts_size() < limit) {
                        *response->add_contacts() = entry->contact.summary();
                    }
                    ++total;
                }
            }
            response->set_total_count(total);
            call.finish();
        });
    });
}

grpc::ServerUnaryReactor *ContactService::FindByPhoneNumber(grpc::CallbackServerContext *context,
                                                            const v1::FindByPhoneNumberRequest *request,
                                                            v1::FindByPhoneNumberResponse *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        const QString number = QString::fromStdString(request->number()).trimmed();
        if (phone::Numbers::digits(number).isEmpty()) {
            call.finish(invalidArgument(QStringLiteral("Not a phone number: %1").arg(number)));
            return;
        }
        whenLoaded(call, [this, response, call, number] {
            const auto matches = m_store.findByPhoneNumber(number);
            for (const auto &m : matches) {
                *response->add_matches() = m;
            }
            call.finish();
        });
    });
}

grpc::ServerUnaryReactor *ContactService::GetContactPhoto(grpc::CallbackServerContext *context,
                                                          const v1::GetContactPhotoRequest *request,
                                                          v1::ContactPhoto *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        const int size = request->max_size() == 0 ? DefaultPhotoSize : request->max_size();
        if (size < MinPhotoSize || size > MaxPhotoSize) {
            call.finish(invalidArgument(QStringLiteral("max_size must be %1 .. %2").arg(MinPhotoSize).arg(MaxPhotoSize)));
            return;
        }
        whenLoaded(call, [this, request, response, call, size] {
            const auto id = fromApiId(request->contact_id());
            const auto *entry = id ? m_store.contact(*id) : nullptr;
            if (!entry) {
                call.finish(noContact(request->contact_id()));
                return;
            }
            // Pictures given as a URL aren't downloaded: none.
            QImage image = entry->photo.isIntern() ? entry->photo.data() : QImage();
            if (image.isNull()) {
                call.finish(notFound(QStringLiteral("Contact %1 has no picture").arg(QString::fromStdString(request->contact_id()))));
                return;
            }
            if (image.width() > size || image.height() > size) {
                image = image.scaled(size, size, Qt::KeepAspectRatio, Qt::SmoothTransformation);
            }
            QByteArray jpeg;
            QBuffer buffer(&jpeg);
            buffer.open(QIODevice::WriteOnly);
            if (!image.convertToFormat(QImage::Format_RGB32).save(&buffer, "JPEG", 85)) {
                call.finish(grpc::Status(grpc::StatusCode::INTERNAL, "The picture couldn't be converted"));
                return;
            }
            response->set_jpeg(jpeg.toStdString());
            response->set_width(image.width());
            response->set_height(image.height());
            call.finish();
        });
    });
}

grpc::ServerUnaryReactor *ContactService::CreateContact(grpc::CallbackServerContext *context,
                                                        const v1::CreateContactRequest *request,
                                                        v1::Contact *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        if (m_readOnly) {
            call.finish(readOnlyStatus());
            return;
        }
        whenLoaded(call, [this, request, response, call] {
            qint64 book = -1;
            if (request->address_book_id().empty()) {
                for (const auto &b : m_store.addressBooks()) {
                    if (!b.read_only()) {
                        book = fromApiId(b.id()).value_or(-1);
                        break;
                    }
                }
                if (book < 0) {
                    call.finish(grpc::Status(grpc::StatusCode::FAILED_PRECONDITION,
                                             "No writable address book (turn on contacts for an account)"));
                    return;
                }
            } else {
                const auto id = fromApiId(request->address_book_id());
                if (!id || !m_store.addressBook(*id)) {
                    call.finish(notFound(QStringLiteral("No address book %1").arg(QString::fromStdString(request->address_book_id()))));
                    return;
                }
                book = *id;
            }
            m_store.create(book, request->contact(), [response, call](grpc::Status status, const v1::Contact &contact) {
                if (status.ok()) {
                    *response = contact;
                }
                call.finish(status);
            });
        });
    });
}

grpc::ServerUnaryReactor *ContactService::UpdateContact(grpc::CallbackServerContext *context,
                                                        const v1::UpdateContactRequest *request,
                                                        v1::Contact *response)
{
    return onQt(context, [this, request, response](UnaryCall call) {
        if (m_readOnly) {
            call.finish(readOnlyStatus());
            return;
        }
        if (request->revision() < 0) {
            call.finish(invalidArgument(QStringLiteral("revision can't be negative")));
            return;
        }
        QStringList paths;
        for (const auto &path : request->update_mask().paths()) {
            paths << QString::fromStdString(path);
        }
        whenLoaded(call, [this, request, response, call, paths] {
            const auto id = fromApiId(request->contact_id());
            if (!id || !m_store.contact(*id)) {
                call.finish(noContact(request->contact_id()));
                return;
            }
            m_store.update(*id, request->revision(), request->contact(), paths, [response, call](grpc::Status status, const v1::Contact &contact) {
                if (status.ok()) {
                    *response = contact;
                }
                call.finish(status);
            });
        });
    });
}

grpc::ServerUnaryReactor *ContactService::DeleteContact(grpc::CallbackServerContext *context,
                                                        const v1::DeleteContactRequest *request,
                                                        google::protobuf::Empty * /*response*/)
{
    return onQt(context, [this, request](UnaryCall call) {
        if (m_readOnly) {
            call.finish(readOnlyStatus());
            return;
        }
        if (request->revision() < 0) {
            call.finish(invalidArgument(QStringLiteral("revision can't be negative")));
            return;
        }
        whenLoaded(call, [this, request, call] {
            const auto id = fromApiId(request->contact_id());
            if (!id || !m_store.contact(*id)) {
                call.finish(noContact(request->contact_id()));
                return;
            }
            m_store.remove(*id, request->revision(), [call](grpc::Status status) {
                call.finish(status);
            });
        });
    });
}

grpc::ServerWriteReactor<v1::ContactNotice> *ContactService::WatchContacts(grpc::CallbackServerContext * /*context*/,
                                                                          const v1::WatchContactsRequest * /*request*/)
{
    using Writer = StreamWriter<v1::ContactNotice>;
    return startStream<v1::ContactNotice>(Writer::Mode::QueueAll, [this](Writer *writer) {
        m_watchers.insert(writer);
        writer->onClosed([this, writer] {
            m_watchers.erase(writer);
        });
        v1::ContactNotice ready;
        ready.mutable_ready();
        writer->send(ready);
        // Changes are only reported for what the store has loaded.
        if (akonadiAvailable().ok()) {
            m_store.load([](grpc::Status) {});
        }
    });
}

void ContactService::queueNotice()
{
    if (!m_watchers.empty() && !m_coalesce.isActive()) {
        m_coalesce.start();
    }
}

void ContactService::flushNotices()
{
    if (std::exchange(m_addressBooksChanged, false)) {
        v1::ContactNotice notice;
        notice.mutable_address_books_changed();
        for (auto *watcher : m_watchers) {
            watcher->send(notice);
        }
    }
    const auto books = std::exchange(m_contactsChanged, {});
    for (const qint64 book : books) {
        v1::ContactNotice notice;
        notice.mutable_contacts_changed()->set_address_book_id(toApiId(book));
        for (auto *watcher : m_watchers) {
            watcher->send(notice);
        }
    }
}

} // namespace e39pim
