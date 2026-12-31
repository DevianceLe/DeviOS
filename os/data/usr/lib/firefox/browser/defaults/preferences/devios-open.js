// DeviOS (firefox-one): Firefox looks for add-ons in its own folder at every start, not only after an update of Firefox, so the
// add-on DeviOS links (browser/extensions/devios-open@devios.org, unsigned: Alpine's Firefox takes those from its own folder) is
// there from the first start after it came.  4: the application's scope.  Alpine's vendor.js keeps that scope enabled
// (extensions.autoDisableScopes 11).
pref("extensions.startupScanScopes", 4);
