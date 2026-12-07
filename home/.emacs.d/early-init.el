;;; early-init.el --- Early Initialization -*- lexical-binding: t; -*-

;;; Commentary:
;; Loaded before init.el, frame creation, and package initialization.

;;; Code:

(defconst my/emacs-state-root
  (file-name-as-directory
   (expand-file-name "emacs" (or (getenv "XDG_STATE_HOME") "~/.local/state"))))
(defconst my/emacs-data-root
  (file-name-as-directory
   (expand-file-name "emacs" (or (getenv "XDG_DATA_HOME") "~/.local/share"))))
(defconst my/emacs-cache-root
  (file-name-as-directory
   (expand-file-name "emacs" (or (getenv "XDG_CACHE_HOME") "~/.cache"))))

(setq package-user-dir
      (or (getenv "EMACS_PACKAGE_DIR")
          (expand-file-name "elpa" my/emacs-data-root)))

(when (fboundp 'startup-redirect-eln-cache)
  (startup-redirect-eln-cache (expand-file-name "eln-cache" my/emacs-cache-root)))

;; Suppress UI chrome before the initial frame is created to avoid flicker.
(setq frame-inhibit-implied-resize t
      default-frame-alist
      (append '((menu-bar-lines . 0)
                (tool-bar-lines . 0)
                (vertical-scroll-bars . nil)
                (horizontal-scroll-bars . nil)
                (left-fringe . 0)
                (right-fringe . 0))
              default-frame-alist))

;; Defer package initialization until init.el configures archives.
(setq package-enable-at-startup nil)

;;; early-init.el ends here
