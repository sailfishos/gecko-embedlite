/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

export class SailfishWebAuthnPrompt {
  pending = new Map();
  QueryInterface = ChromeUtils.generateQI(["nsIObserver"]);

  observe(subject, topic, data) {
    if (topic === "app-startup") {
      Services.obs.addObserver(this, "sailfish-webauthn-prompt");
      Services.obs.addObserver(this, "sailfish-webauthn-cancel");
    } else if (topic === "sailfish-webauthn-cancel") {
      this.pending.get(data)?.abort();
    } else if (topic === "sailfish-webauthn-prompt") {
      this.confirm(data).catch(console.error);
    }
  }

  async confirm(data) {
    const request = JSON.parse(data);
    const service = Cc["@mozilla.org/webauthn/service;1"].getService(
      Ci.nsIWebAuthnService
    );
    const context = BrowsingContext.get(request.browsingContextId);
    const window = context?.currentWindowGlobal;
    const current = () =>
      window && context.ancestorsAreCurrent &&
      context.currentWindowGlobal === window &&
      window.documentPrincipal.originNoSuffix === request.origin;
    const controller = new AbortController();
    this.pending.get(request.tid)?.abort();
    this.pending.set(request.tid, controller);
    let accepted = false;
    try {
      if (!current()) {
        return;
      }
      const strings = Services.strings.createBundle(
        "chrome://embedlitechrome/locale/webauthn.properties"
      );
      const title = strings.GetStringFromName("title");
      const message = strings.formatStringFromName(
        request.create ? "create" : "get", [request.rp]
      );
      const accept = strings.GetStringFromName("continue");
      const cancel = strings.GetStringFromName("cancel");
      const result = await window.getActor("Prompt").openPrompt({
        promptType: "confirmEx",
        title,
        text: message,
        button0Label: accept,
        button1Label: cancel,
        buttonNumClicked: 1,
      }, controller.signal);
      accepted = !result.promptAborted && result.buttonNumClicked === 0;
    } finally {
      if (this.pending.get(request.tid) === controller) {
        this.pending.delete(request.tid);
      }
      if (controller.signal.aborted) {
        // Native cancellation already settled the transaction.
      } else if (accepted && current()) {
        service.selectionCallback(request.tid, 0);
      } else {
        service.cancel(request.tid);
      }
    }
  }
}
