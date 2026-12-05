/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#ifndef mozilla_dom_SailfishWebAuthnService_h_
#define mozilla_dom_SailfishWebAuthnService_h_
#include "nsIWebAuthnService.h"
#include "nsCOMPtr.h"
#include "nsString.h"
#include "mozilla/UniquePtr.h"
class QJsonObject;
class QTimer;
namespace mozilla::dom {
class SailfishWebAuthnSocket;
class SailfishWebAuthnService final : public nsIWebAuthnService {
 public:
  NS_DECL_THREADSAFE_ISUPPORTS
  NS_DECL_NSIWEBAUTHNSERVICE
  SailfishWebAuthnService() = default;
 private:
  ~SailfishWebAuthnService();
  void SendPending();
  void OnReply(const QJsonObject&);
  void Clear(nsresult, bool aReject = true);
  void NotifyPrompt(bool);
  void StartTimeout(uint32_t);
  SailfishWebAuthnSocket* mSocket = nullptr;
  UniquePtr<QTimer> mTimer;
  nsCOMPtr<nsIWebAuthnRegisterPromise> mRegisterPromise;
  nsCOMPtr<nsIWebAuthnSignPromise> mSignPromise;
  nsCOMPtr<nsIWebAuthnRegisterArgs> mRegisterArgs;
  nsCOMPtr<nsIWebAuthnSignArgs> mSignArgs;
  uint64_t mTransactionId = 0;
  uint64_t mBrowsingContextId = 0;
  bool mWaitingForConsent = false;
};
already_AddRefed<nsIWebAuthnService> NewSailfishWebAuthnService();
}
#endif
