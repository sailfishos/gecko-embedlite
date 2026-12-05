/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#include "SailfishWebAuthnService.h"
#include "WebAuthnResult.h"
#include "mozilla/Services.h"
#include "nsIObserverService.h"
#include "nsThreadUtils.h"
#include <QtCore/QCryptographicHash>
#include <QtCore/QElapsedTimer>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QTimer>
#include <QtCore/QtEndian>
#include <QtNetwork/QLocalSocket>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <functional>

namespace mozilla::dom {
namespace {
constexpr uint32_t kMaxFrame = 65536;

QString Text(const nsAString& value) {
  return QString::fromUtf16(reinterpret_cast<const ushort*>(value.BeginReading()),
                            value.Length());
}
QString Encode(const nsTArray<uint8_t>& value) {
  return QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(value.Elements()),
                                      value.Length()).toBase64());
}
bool Decode(const QJsonValue& value, nsTArray<uint8_t>& output) {
  if (!value.isString()) return false;
  QByteArray encoded = value.toString().toLatin1();
  QByteArray decoded = QByteArray::fromBase64(encoded);
  if (decoded.toBase64() != encoded) return false;
  output.Clear();
  output.AppendElements(reinterpret_cast<const uint8_t*>(decoded.constData()), decoded.size());
  return true;
}
QString SocketPath() {
  return QStringLiteral("/run/user/%1/sailfishsecretsd/webauthn").arg(uint(getuid()));
}
bool TrustedPeer(QLocalSocket& socket) {
  struct ucred peer = {};
  socklen_t size = sizeof(peer);
  if (getsockopt(socket.socketDescriptor(), SOL_SOCKET, SO_PEERCRED, &peer, &size)
      || size != sizeof(peer) || peer.uid != getuid()) return false;
  const QByteArray proc = QStringLiteral("/proc/%1/exe").arg(peer.pid).toLatin1();
  char executable[256] = {};
  const ssize_t length = readlink(proc.constData(), executable, sizeof(executable) - 1);
  if (length <= 0 || strcmp(executable, "/usr/bin/sailfishsecretsd")) return false;
  struct stat info = {};
  return !stat(executable, &info) && S_ISREG(info.st_mode) && info.st_uid == 0
      && !(info.st_mode & (S_IWGRP | S_IWOTH));
}
QByteArray Frame(const QJsonObject& json) {
  QByteArray data = QJsonDocument(json).toJson(QJsonDocument::Compact);
  if (data.isEmpty() || data.size() > int(kMaxFrame)) return QByteArray();
  uint32_t size = qToLittleEndian(uint32_t(data.size()));
  return QByteArray(reinterpret_cast<const char*>(&size), sizeof(size)) + data;
}
int Parse(const QByteArray& input, QJsonObject& result) {
  if (input.size() < 4) return 0;
  uint32_t size = qFromLittleEndian<uint32_t>(reinterpret_cast<const uchar*>(input.constData()));
  if (!size || size > kMaxFrame || input.size() > int(size + 4)) return -1;
  if (input.size() < int(size + 4)) return 0;
  auto document = QJsonDocument::fromJson(input.mid(4));
  if (!document.isObject()) return -1;
  result = document.object();
  return 1;
}
}

class SailfishWebAuthnSocket final : public QObject {
 public:
  explicit SailfishWebAuthnSocket(std::function<void(const QJsonObject&)> callback)
      : mCallback(std::move(callback)) {
    mSocket.setReadBufferSize(kMaxFrame + 4);
    connect(&mSocket, &QLocalSocket::connected, this, [this]() {
      if (!TrustedPeer(mSocket) || mSocket.write(mFrame) != mFrame.size()) Finish({});
    });
    connect(&mSocket, &QLocalSocket::readyRead, this, [this]() {
      mInput += mSocket.readAll();
      QJsonObject result;
      int parsed = Parse(mInput, result);
      if (parsed) Finish(parsed > 0 ? result : QJsonObject());
    });
    connect(&mSocket, &QLocalSocket::disconnected, this, [this]() { Finish({}); });
    connect(&mSocket, static_cast<void (QLocalSocket::*)(QLocalSocket::LocalSocketError)>(
                &QLocalSocket::error), this, [this](QLocalSocket::LocalSocketError) { Finish({}); });
  }
  void Send(const QJsonObject& json) {
    mFrame = Frame(json);
    if (mFrame.isEmpty()) { Finish({}); return; }
    mSocket.connectToServer(SocketPath());
  }
  void Cancel() {
    mCallback = nullptr;
    mSocket.abort();
    deleteLater();
  }
 private:
  void Finish(const QJsonObject& result) {
    if (!mCallback) return;
    auto callback = std::move(mCallback);
    mCallback = nullptr;
    mSocket.abort();
    deleteLater();
    callback(result);
  }
  std::function<void(const QJsonObject&)> mCallback;
  QLocalSocket mSocket;
  QByteArray mFrame;
  QByteArray mInput;
};

NS_IMPL_ISUPPORTS(SailfishWebAuthnService, nsIWebAuthnService)
SailfishWebAuthnService::~SailfishWebAuthnService() { Clear(NS_OK, false); }
already_AddRefed<nsIWebAuthnService> NewSailfishWebAuthnService() {
  RefPtr<SailfishWebAuthnService> service = new SailfishWebAuthnService();
  return service.forget();
}

NS_IMETHODIMP SailfishWebAuthnService::GetIsUVPAA(bool* result) {
  NS_ENSURE_ARG_POINTER(result);
  *result = false;
  // WebAuthnTransactionParent performs this query on a background task.
  if (NS_IsMainThread()) return NS_ERROR_NOT_AVAILABLE;
  QElapsedTimer deadline;
  deadline.start();
  QLocalSocket socket;
  socket.setReadBufferSize(kMaxFrame + 4);
  socket.connectToServer(SocketPath());
  if (!socket.waitForConnected(2000) || !TrustedPeer(socket)) return NS_OK;
  QByteArray frame = Frame(QJsonObject{{QStringLiteral("v"), 1},
                                     {QStringLiteral("op"), QStringLiteral("available")}});
  if (socket.write(frame) != frame.size()) return NS_OK;
  QByteArray input;
  while (deadline.elapsed() < 2000) {
    input += socket.readAll();
    QJsonObject response;
    int parsed = Parse(input, response);
    if (parsed) {
      *result = parsed > 0 && response.value(QStringLiteral("available")).isBool()
                && response.value(QStringLiteral("available")).toBool();
      return NS_OK;
    }
    if (!socket.waitForReadyRead(qMax(1, 2000 - int(deadline.elapsed())))) return NS_OK;
  }
  return NS_OK;
}

void SailfishWebAuthnService::StartTimeout(uint32_t timeout) {
  mTimer = MakeUnique<QTimer>();
  mTimer->setSingleShot(true);
  QObject::connect(mTimer.get(), &QTimer::timeout, mTimer.get(), [this]() {
    Clear(NS_ERROR_DOM_NOT_ALLOWED_ERR);
  });
  mTimer->start(qBound(1, int(qMin(timeout, uint32_t(120000))), 120000));
}

void SailfishWebAuthnService::NotifyPrompt(bool create) {
  nsString origin, rp;
  if (create) {
    (void)mRegisterArgs->GetOrigin(origin);
    (void)mRegisterArgs->GetRpId(rp);
  } else {
    (void)mSignArgs->GetOrigin(origin);
    (void)mSignArgs->GetRpId(rp);
  }
  QJsonObject request{{QStringLiteral("tid"), QString::number(mTransactionId)},
                      {QStringLiteral("browsingContextId"), QString::number(mBrowsingContextId)},
                      {QStringLiteral("rp"), Text(rp)}, {QStringLiteral("origin"), Text(origin)},
                      {QStringLiteral("create"), create}};
  QByteArray json = QJsonDocument(request).toJson(QJsonDocument::Compact);
  nsCOMPtr<nsIObserverService> observer = services::GetObserverService();
  if (!observer || NS_FAILED(observer->NotifyObservers(nullptr, "sailfish-webauthn-prompt",
                     NS_ConvertUTF8toUTF16(json.constData()).get()))) Clear(NS_ERROR_DOM_NOT_ALLOWED_ERR);
}

NS_IMETHODIMP SailfishWebAuthnService::MakeCredential(
    uint64_t tid, uint64_t context, nsIWebAuthnRegisterArgs* args,
    nsIWebAuthnRegisterPromise* promise) {
  MOZ_ASSERT(NS_IsMainThread());
  NS_ENSURE_ARG_POINTER(args);
  NS_ENSURE_ARG_POINTER(promise);
  nsString resident, attachment;
  nsTArray<int32_t> algorithms;
  bool privateBrowsing = true, largeBlob = false, enforce = false;
  uint32_t timeout = 60000;
  if (NS_FAILED(args->GetPrivateBrowsing(&privateBrowsing)) || privateBrowsing
      || mRegisterPromise || mSignPromise) {
    promise->Reject(NS_ERROR_DOM_NOT_ALLOWED_ERR); return NS_OK;
  }
  if (NS_FAILED(args->GetResidentKey(resident)) || resident.EqualsLiteral("required")
      || NS_FAILED(args->GetCoseAlgs(algorithms)) || !algorithms.Contains(-7)
      || (NS_SUCCEEDED(args->GetAuthenticatorAttachment(attachment))
          && attachment.EqualsLiteral("cross-platform"))
      || (NS_SUCCEEDED(args->GetLargeBlobSupportRequired(&largeBlob)) && largeBlob)
      || (NS_SUCCEEDED(args->GetEnforceCredentialProtectionPolicy(&enforce)) && enforce)) {
    promise->Reject(NS_ERROR_DOM_NOT_SUPPORTED_ERR); return NS_OK;
  }
  (void)args->GetTimeoutMS(&timeout);
  mTransactionId = tid; mBrowsingContextId = context;
  mWaitingForConsent = true; mRegisterPromise = promise; mRegisterArgs = args;
  StartTimeout(timeout);
  NotifyPrompt(true);
  return NS_OK;
}

NS_IMETHODIMP SailfishWebAuthnService::GetAssertion(
    uint64_t tid, uint64_t context, nsIWebAuthnSignArgs* args,
    nsIWebAuthnSignPromise* promise) {
  MOZ_ASSERT(NS_IsMainThread());
  NS_ENSURE_ARG_POINTER(args);
  NS_ENSURE_ARG_POINTER(promise);
  nsTArray<nsTArray<uint8_t>> ids;
  nsString appId;
  bool conditional = false;
  if (mRegisterPromise || mSignPromise) {
    promise->Reject(NS_ERROR_DOM_NOT_ALLOWED_ERR); return NS_OK;
  }
  if (NS_FAILED(args->GetAllowList(ids)) || ids.IsEmpty()
      || (NS_SUCCEEDED(args->GetConditionallyMediated(&conditional)) && conditional)
      || (NS_SUCCEEDED(args->GetAppId(appId)) && !appId.IsEmpty())) {
    promise->Reject(NS_ERROR_DOM_NOT_SUPPORTED_ERR); return NS_OK;
  }
  uint32_t timeout = 60000;
  (void)args->GetTimeoutMS(&timeout);
  mTransactionId = tid; mBrowsingContextId = context;
  mWaitingForConsent = true; mSignPromise = promise; mSignArgs = args;
  StartTimeout(timeout);
  NotifyPrompt(false);
  return NS_OK;
}

NS_IMETHODIMP SailfishWebAuthnService::SelectionCallback(uint64_t tid, uint64_t index) {
  if (mWaitingForConsent && tid == mTransactionId) {
    if (index) { Clear(NS_ERROR_DOM_NOT_ALLOWED_ERR); return NS_OK; }
    mWaitingForConsent = false;
    SendPending();
  }
  return NS_OK;
}
NS_IMETHODIMP SailfishWebAuthnService::Cancel(uint64_t tid) {
  if (tid == mTransactionId) Clear(NS_ERROR_DOM_NOT_ALLOWED_ERR);
  return NS_OK;
}
NS_IMETHODIMP SailfishWebAuthnService::Reset() {
  Clear(NS_OK, false);
  return NS_OK;
}

NS_IMETHODIMP SailfishWebAuthnService::HasPendingConditionalGet(uint64_t, const nsAString&, uint64_t* result) { if (result) *result=0; return NS_OK; }
NS_IMETHODIMP SailfishWebAuthnService::GetAutoFillEntries(uint64_t, nsIWebAuthnAutoFillEntriesCallback*) { return NS_ERROR_NOT_IMPLEMENTED; }
NS_IMETHODIMP SailfishWebAuthnService::GetAutoFillEntriesForRpId(const nsAString&, const nsTArray<nsTArray<uint8_t>>&, nsIWebAuthnAutoFillEntriesCallback*) { return NS_ERROR_NOT_IMPLEMENTED; }
NS_IMETHODIMP SailfishWebAuthnService::SelectAutoFillEntry(uint64_t, const nsTArray<uint8_t>&) { return NS_ERROR_NOT_IMPLEMENTED; }
NS_IMETHODIMP SailfishWebAuthnService::ResumeConditionalGet(uint64_t) { return NS_ERROR_NOT_IMPLEMENTED; }
NS_IMETHODIMP SailfishWebAuthnService::PinCallback(uint64_t, const nsACString&) { return NS_ERROR_NOT_IMPLEMENTED; }
NS_IMETHODIMP SailfishWebAuthnService::SetHasAttestationConsent(uint64_t, bool) { return NS_ERROR_NOT_IMPLEMENTED; }
NS_IMETHODIMP SailfishWebAuthnService::AddVirtualAuthenticator(const nsACString&, const nsACString&, bool, bool, bool, bool, nsACString&) { return NS_ERROR_NOT_IMPLEMENTED; }
NS_IMETHODIMP SailfishWebAuthnService::RemoveVirtualAuthenticator(const nsACString&) { return NS_ERROR_NOT_IMPLEMENTED; }
NS_IMETHODIMP SailfishWebAuthnService::AddCredential(const nsACString&, const nsACString&, bool, const nsACString&, const nsACString&, const nsACString&, uint32_t) { return NS_ERROR_NOT_IMPLEMENTED; }
NS_IMETHODIMP SailfishWebAuthnService::GetCredentials(const nsACString&, nsTArray<RefPtr<nsICredentialParameters>>&) { return NS_ERROR_NOT_IMPLEMENTED; }
NS_IMETHODIMP SailfishWebAuthnService::RemoveCredential(const nsACString&, const nsACString&) { return NS_ERROR_NOT_IMPLEMENTED; }
NS_IMETHODIMP SailfishWebAuthnService::RemoveAllCredentials(const nsACString&) { return NS_ERROR_NOT_IMPLEMENTED; }
NS_IMETHODIMP SailfishWebAuthnService::SetUserVerified(const nsACString&, bool) { return NS_ERROR_NOT_IMPLEMENTED; }
NS_IMETHODIMP SailfishWebAuthnService::Listen() { return NS_ERROR_NOT_IMPLEMENTED; }
NS_IMETHODIMP SailfishWebAuthnService::RunCommand(const nsACString&) { return NS_ERROR_NOT_IMPLEMENTED; }


void SailfishWebAuthnService::SendPending() {
  nsString rp;
  nsTArray<uint8_t> hash;
  nsTArray<nsTArray<uint8_t>> ids;
  if (mRegisterArgs) {
    (void)mRegisterArgs->GetRpId(rp);
    (void)mRegisterArgs->GetClientDataHash(hash);
    (void)mRegisterArgs->GetExcludeList(ids);
  } else if (mSignArgs) {
    (void)mSignArgs->GetRpId(rp);
    (void)mSignArgs->GetClientDataHash(hash);
    (void)mSignArgs->GetAllowList(ids);
  } else { Clear(NS_ERROR_DOM_NOT_ALLOWED_ERR); return; }
  if (hash.Length() != 32 || ids.Length() > 64 || rp.IsEmpty()) {
    Clear(NS_ERROR_DOM_NOT_ALLOWED_ERR); return;
  }
  QJsonArray encodedIds;
  for (const auto& id : ids) {
    if (id.IsEmpty() || id.Length() > 1023) { Clear(NS_ERROR_DOM_NOT_ALLOWED_ERR); return; }
    encodedIds.append(Encode(id));
  }
  QJsonObject request{{QStringLiteral("v"), 1},
                      {QStringLiteral("op"), QString::fromLatin1(mRegisterArgs ? "create" : "get")},
                      {QStringLiteral("rp"), Text(rp)}, {QStringLiteral("hash"), Encode(hash)},
                      {QStringLiteral("ids"), encodedIds}};
  mSocket = new SailfishWebAuthnSocket([this](const QJsonObject& response) {
    RefPtr<SailfishWebAuthnService> self = this;
    mSocket = nullptr;
    OnReply(response);
  });
  mSocket->Send(request);
}

void SailfishWebAuthnService::OnReply(const QJsonObject& response) {
  if (!mRegisterPromise && !mSignPromise) return;
  if (response.contains(QStringLiteral("error"))) {
    Clear(response.value(QStringLiteral("error")).toString() == QStringLiteral("InvalidStateError")
          ? NS_ERROR_DOM_INVALID_STATE_ERR : NS_ERROR_DOM_NOT_ALLOWED_ERR);
    return;
  }
  nsTArray<uint8_t> id;
  if (!Decode(response.value(QStringLiteral("id")), id) || id.Length() != 32) {
    Clear(NS_ERROR_DOM_NOT_ALLOWED_ERR); return;
  }
  if (mRegisterPromise) {
    nsTArray<uint8_t> attestation;
    if (!Decode(response.value(QStringLiteral("attestation")), attestation)
        || attestation.IsEmpty() || attestation.Length() > 1024) {
      Clear(NS_ERROR_DOM_NOT_ALLOWED_ERR); return;
    }
    nsCString clientData;
    (void)mRegisterArgs->GetClientDataJSON(clientData);
    nsTArray<nsString> transports;
    transports.AppendElement(u"internal"_ns);
    RefPtr<WebAuthnRegisterResult> result = new WebAuthnRegisterResult(
        attestation, Some(clientData), id, transports, Some(nsString(u"platform"_ns)),
        Nothing(), Nothing(), Nothing(), Nothing());
    bool credProps = false;
    if (NS_SUCCEEDED(mRegisterArgs->GetCredProps(&credProps)) && credProps)
      (void)result->SetCredPropsRk(false);
    nsCOMPtr<nsIWebAuthnRegisterPromise> promise = mRegisterPromise;
    Clear(NS_OK, false);
    promise->Resolve(result);
  } else {
    nsTArray<uint8_t> authData, signature, empty;
    nsTArray<nsTArray<uint8_t>> ids;
    (void)mSignArgs->GetAllowList(ids);
    nsString rp;
    (void)mSignArgs->GetRpId(rp);
    QByteArray rpHash = QCryptographicHash::hash(Text(rp).toUtf8(), QCryptographicHash::Sha256);
    if (!ids.Contains(id) || !Decode(response.value(QStringLiteral("authData")), authData)
        || authData.Length() != 37 || authData[32] != 0x05
        || memcmp(authData.Elements(), rpHash.constData(), 32)
        || !Decode(response.value(QStringLiteral("signature")), signature)
        || signature.IsEmpty() || signature.Length() > 80) {
      Clear(NS_ERROR_DOM_NOT_ALLOWED_ERR); return;
    }
    nsCString clientData;
    (void)mSignArgs->GetClientDataJSON(clientData);
    RefPtr<WebAuthnSignResult> result = new WebAuthnSignResult(
        authData, Some(clientData), id, signature, empty, Some(nsString(u"platform"_ns)),
        Nothing(), Nothing(), Nothing(), Nothing(), Nothing());
    nsCOMPtr<nsIWebAuthnSignPromise> promise = mSignPromise;
    Clear(NS_OK, false);
    promise->Resolve(result);
  }
}

void SailfishWebAuthnService::Clear(nsresult reason, bool reject) {
  const bool cancelConsent = mWaitingForConsent;
  const uint64_t consentId = mTransactionId;
  if (mTimer) mTimer->stop();
  if (mSocket) { auto* socket = mSocket; mSocket = nullptr; socket->Cancel(); }
  nsCOMPtr<nsIWebAuthnRegisterPromise> registration = mRegisterPromise;
  nsCOMPtr<nsIWebAuthnSignPromise> assertion = mSignPromise;
  mRegisterPromise = nullptr; mSignPromise = nullptr;
  mRegisterArgs = nullptr; mSignArgs = nullptr;
  mWaitingForConsent = false; mTransactionId = 0; mBrowsingContextId = 0;
  if (cancelConsent) {
    nsCOMPtr<nsIObserverService> observer = services::GetObserverService();
    if (observer) {
      const QByteArray id = QString::number(consentId).toUtf8();
      observer->NotifyObservers(nullptr, "sailfish-webauthn-cancel",
                                NS_ConvertUTF8toUTF16(id.constData()).get());
    }
  }
  if (reject) {
    if (registration) registration->Reject(reason);
    if (assertion) assertion->Reject(reason);
  }
}
}
