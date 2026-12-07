;;; init.el --- Emacs Configuration -*- lexical-binding: t; -*-

;;; Commentary:
;; Minimalist polish pass over Emacs defaults.

;;; Code:

(require 'cl-lib)

(defvar my/emacs-state-root
  (file-name-as-directory
   (expand-file-name "emacs" (or (getenv "XDG_STATE_HOME") "~/.local/state"))))
(defvar my/emacs-data-root
  (file-name-as-directory
   (expand-file-name "emacs" (or (getenv "XDG_DATA_HOME") "~/.local/share"))))
(defvar my/emacs-cache-root
  (file-name-as-directory
   (expand-file-name "emacs" (or (getenv "XDG_CACHE_HOME") "~/.cache"))))

(dolist (dir (list my/emacs-state-root my/emacs-data-root my/emacs-cache-root))
  (make-directory dir t)
  (set-file-modes dir #o700))

;; Keep Custom and built-in state files out of ~/.emacs.d/.
(setq custom-file (expand-file-name "custom.el" my/emacs-state-root))
(let ((transient-dir (expand-file-name "transient/" my/emacs-state-root)))
  (setopt tramp-persistency-file-name (expand-file-name "tramp" my/emacs-state-root)
          bookmark-default-file (expand-file-name "bookmarks.eld" my/emacs-state-root)
          project-list-file (expand-file-name "projects.eld" my/emacs-state-root)
          transient-history-file (expand-file-name "history.el" transient-dir)
          transient-levels-file (expand-file-name "levels.el" transient-dir)
          transient-values-file (expand-file-name "values.el" transient-dir)))

;; ============================================================================
;; PACKAGE MANAGEMENT
;; ============================================================================

(require 'package)
(add-to-list 'package-archives '("melpa" . "https://melpa.org/packages/") t)
(package-initialize)

(require 'use-package)
(setopt use-package-always-ensure t)

;; ============================================================================
;; BASIC UI & ENVIRONMENT
;; ============================================================================

(setopt ring-bell-function #'ignore
        initial-buffer-choice t
        display-line-numbers-type 'relative
        dired-dwim-target t)

(winner-mode 1)
(column-number-mode 1)
(global-display-line-numbers-mode 1)
(fido-vertical-mode 1)
(set-face-attribute 'default nil :height 170)

;; The daemon starts with a short PATH. Let Emacs and its subprocesses find
;; per-user tools and the coding agents that alcove drives.
(let ((path-entries (mapcar #'directory-file-name
                            (split-string (or (getenv "PATH") "") path-separator t))))
  (dolist (dir '("~/.local/bin" "~/.opencode/bin"))
    (let ((dir (directory-file-name (expand-file-name dir))))
      (add-to-list 'exec-path dir)
      (unless (member dir path-entries)
        (push dir path-entries)
        (setenv "PATH" (concat dir path-separator (getenv "PATH")))))))

;; Centralized recovery files: projects never receive `~`, `#...#`, `.#...`,
;; or Custom artifacts.
(let ((backup-dir (expand-file-name "backups/" my/emacs-state-root))
      (auto-save-dir (expand-file-name "auto-save/" my/emacs-state-root))
      (lock-dir (expand-file-name "locks/" my/emacs-state-root)))
  (dolist (dir (list backup-dir auto-save-dir lock-dir))
    (make-directory dir t)
    (set-file-modes dir #o700))
  (setopt backup-directory-alist `(("." . ,backup-dir))
          auto-save-file-name-transforms `((".*" ,auto-save-dir sha256))
          auto-save-list-file-prefix (expand-file-name "sessions/" auto-save-dir)
          lock-file-name-transforms `((".*" ,lock-dir sha256))
          make-backup-files t
          auto-save-default t
          backup-by-copying t
          version-control t
          kept-new-versions 10
          kept-old-versions 2
          delete-old-versions t
          auto-save-timeout 20
          auto-save-interval 200))

;; ============================================================================
;; COMPILATION
;; ============================================================================

(declare-function compilation-read-command "compile")

(defun my/compile ()
  "Run `compile' with an empty initial prompt while preserving history."
  (interactive)
  (require 'compile)
  (compile (compilation-read-command "")))

(defun my/select-compilation-window (buf _status)
  "Select the window showing BUF when a compilation finishes."
  (when-let* ((win (get-buffer-window buf)))
    (select-window win)))

(use-package compile
  :ensure nil
  :defer t
  :custom
  (compile-command ""))

(add-hook 'compilation-finish-functions #'my/select-compilation-window)

(keymap-global-set "<remap> <compile>" #'my/compile)

(add-to-list 'display-buffer-alist
             `(,(rx bos "*compilation*" eos)
               (display-buffer-reuse-window display-buffer-at-bottom)
               (window-height . 0.4)
               (preserve-size . (nil . t))
               (post-command-select-window . t)))

;; ============================================================================
;; DIRED
;; ============================================================================

(use-package dired
  :ensure nil
  :defer t
  :bind (:map dired-mode-map
              ("_" . dired-create-empty-file)))

;; ============================================================================
;; PACKAGES
;; ============================================================================

;; Evil Mode
(use-package evil
  :init
  ;; Must be set before Evil loads.
  (setq evil-want-integration t
        evil-want-keybinding nil
        evil-want-C-u-scroll t
        evil-want-C-i-jump t
        evil-undo-system 'undo-redo)
  :custom
  (evil-insert-state-cursor 'box)
  :config
  (evil-mode 1)

  ;; Default `d' to the black-hole register while honoring explicit registers.
  (evil-define-operator my/evil-delete-blackhole (beg end type register yank-handler)
    "Delete text from BEG to END, defaulting to the black-hole register."
    (interactive "<R><x><y>")
    (evil-delete beg end type (or register ?_) yank-handler))

  (keymap-set evil-normal-state-map "d" #'my/evil-delete-blackhole)
  (keymap-set evil-visual-state-map "d" #'my/evil-delete-blackhole)

  ;; Ex commands & initial states
  (evil-ex-define-cmd "Man" #'man)
  (evil-ex-define-cmd "compile" #'my/compile)
  (evil-ex-define-cmd "recompile" #'recompile)
  (evil-set-initial-state 'Man-mode 'normal)
  (evil-set-initial-state 'compilation-mode 'normal)
  (evil-set-initial-state 'dired-mode 'emacs)

  ;; Clipboard-style paste (keep `C-v' as visual-block in normal state).
  (evil-define-key 'insert 'global (kbd "C-v") #'yank)
  (evil-define-key 'insert 'global (kbd "C-S-v") #'yank)
  (evil-define-key 'normal 'global (kbd "C-S-v") #'evil-paste-after)

  ;; Keep Emacs Dired bindings but allow Evil `:' and `/'.
  (with-eval-after-load 'dired
    (keymap-set dired-mode-map ":" #'evil-ex)
    (keymap-set dired-mode-map "/" #'evil-search-forward)))

;; Gruber-darker theme
(use-package gruber-darker-theme
  :config
  (load-theme 'gruber-darker t)
  ;; The 2023 theme stores nil foreground/background values. Emacs 30+ warns
  ;; once per affected face on every new frame. Sanitize the registered theme
  ;; settings in memory, preserving package updates and the theme's appearance.
  (cl-labels ((sanitize-colors
               (form)
               (when (consp form)
                 (let ((tail form))
                   (while (consp tail)
                     (when (and (memq (car tail) '(:foreground :background))
                                (consp (cdr tail))
                                (null (cadr tail)))
                       (setcar (cdr tail) 'unspecified))
                     (sanitize-colors (car tail))
                     (setq tail (cdr tail)))))))
    (let ((settings (copy-tree (get 'gruber-darker 'theme-settings))))
      (sanitize-colors settings)
      (put 'gruber-darker 'theme-settings settings)
      ;; Re-register per-face theme specs from the corrected settings so new
      ;; frames inherit the sanitized values.
      (disable-theme 'gruber-darker)
      (enable-theme 'gruber-darker))))

;; Tree-sitter grammars live in XDG cache.
(when (treesit-available-p)
  (add-to-list 'treesit-extra-load-path
               (expand-file-name "tree-sitter" my/emacs-cache-root)))

;; Go (built-in `go-ts-mode' handles .go / go.mod / go.work automatically once
;; grammars are installed; format with `gofmt' on save).
(defun my/gofmt-buffer ()
  "Format the current Go buffer with `gofmt', preserving point and mark."
  (interactive)
  (when (executable-find "gofmt")
    (let ((src (current-buffer)))
      (with-temp-buffer
        (let ((out (current-buffer)))
          (when (zerop (with-current-buffer src
                         (call-process-region (point-min) (point-max)
                                              "gofmt" nil (list out nil) nil)))
            (with-current-buffer src
              (replace-region-contents (point-min) (point-max) out))))))))

(use-package go-ts-mode
  :ensure nil
  :defer t
  :custom
  (go-ts-indent-offset 4)
  :hook
  (go-ts-mode . (lambda ()
                  (setq-local tab-width 4)
                  (add-hook 'before-save-hook #'my/gofmt-buffer nil t))))

;; Nix
(use-package nix-mode
  :mode "\\.nix\\'")

;; Python: built-in python.el already handles .py; no package needed.

;; Odin: `odin-mode' base remapped to `odin-ts-mode' once the grammar is present.
;; Emacs 30+ already ships `((odin-mode odin-ts-mode) . ("ols"))' in Eglot.
(use-package odin-mode
  :vc (:url "https://github.com/mattt-b/odin-mode" :rev :newest)
  :mode "\\.odin\\'")

(use-package odin-ts-mode
  :vc (:url "https://github.com/Sampie159/odin-ts-mode" :rev :newest)
  :when (treesit-available-p)
  :defer t
  :init
  (with-eval-after-load 'treesit
    (add-to-list 'treesit-language-source-alist
                 '(odin "https://github.com/tree-sitter-grammars/tree-sitter-odin" "v1.3.0")))
  (when (treesit-language-available-p 'odin)
    (add-to-list 'major-mode-remap-alist '(odin-mode . odin-ts-mode))))

;; VTerm
(use-package vterm
  :bind ("C-c t" . vterm)
  :custom
  ;; Keep shell enhancers out of vterm (vterm already sets INSIDE_EMACS=vterm).
  (vterm-environment '("BLESH_AUTO_DISABLE=1")))

;; Magit
(use-package magit
  :defer t)

;; alcove: a popup for coding agents (OpenCode, Claude Code, Codex).
;; The repo moved to nottzaid/alcove, but its elisp symbols are still `alcove'.
;; Update with M-x package-vc-upgrade RET alcove.
(use-package alcove
  :vc (:url "https://github.com/nottzaid/alcove" :rev :newest)
  :bind (("C-c o" . alcove)
         ("C-c h" . alcove-toggle)
         ("C-c r" . alcove-resume)))

;; Buffer-local direnv (enabled late so it wraps other modes cleanly).
(use-package envrc
  :hook (after-init . envrc-global-mode))

(when (file-readable-p custom-file)
  (load custom-file nil t))

;;; init.el ends here
