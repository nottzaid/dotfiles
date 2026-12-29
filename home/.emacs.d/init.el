;;; init.el --- Emacs Configuration -*- lexical-binding: t; -*-

;;; Code:

;; XDG directories & native-comp/package paths (keep ~/.emacs.d/ clean).
(defun my/xdg-dir (env fallback)
  (let ((dir (file-name-as-directory
              (expand-file-name "emacs" (or (getenv env) fallback)))))
    (make-directory dir t)
    (set-file-modes dir #o700)
    dir))

(defconst my/emacs-state-root (my/xdg-dir "XDG_STATE_HOME" "~/.local/state"))
(defconst my/emacs-data-root  (my/xdg-dir "XDG_DATA_HOME"  "~/.local/share"))
(defconst my/emacs-cache-root (my/xdg-dir "XDG_CACHE_HOME" "~/.cache"))

(when (fboundp 'startup-redirect-eln-cache)
  (startup-redirect-eln-cache (expand-file-name "eln-cache" my/emacs-cache-root)))

(setq custom-file (expand-file-name "custom.el" my/emacs-state-root)
      package-user-dir (or (getenv "EMACS_PACKAGE_DIR")
                           (expand-file-name "elpa" my/emacs-data-root)))

(let ((transient-dir (expand-file-name "transient/" my/emacs-state-root))
      (backup-dir    (expand-file-name "backups/"   my/emacs-state-root))
      (auto-save-dir (expand-file-name "auto-save/" my/emacs-state-root))
      (lock-dir      (expand-file-name "locks/"     my/emacs-state-root)))
  (dolist (dir (list backup-dir auto-save-dir lock-dir))
    (make-directory dir t)
    (set-file-modes dir #o700))
  (setopt tramp-persistency-file-name (expand-file-name "tramp" my/emacs-state-root)
          bookmark-default-file (expand-file-name "bookmarks.eld" my/emacs-state-root)
          project-list-file (expand-file-name "projects.eld" my/emacs-state-root)
          transient-history-file (expand-file-name "history.el" transient-dir)
          transient-levels-file (expand-file-name "levels.el" transient-dir)
          transient-values-file (expand-file-name "values.el" transient-dir)
          backup-directory-alist `(("." . ,backup-dir))
          auto-save-file-name-transforms `((".*" ,auto-save-dir sha256))
          auto-save-list-file-prefix (expand-file-name "sessions/" auto-save-dir)
          lock-file-name-transforms `((".*" ,lock-dir sha256))
          backup-by-copying t
          version-control t
          kept-new-versions 10
          delete-old-versions t
          auto-save-timeout 20
          auto-save-interval 200))

;; Packages
(require 'package)
(add-to-list 'package-archives '("melpa" . "https://melpa.org/packages/") t)
(package-initialize)
(require 'use-package)
(setopt use-package-always-ensure t)

;; UI & environment
(setopt frame-inhibit-implied-resize t
        ring-bell-function #'ignore
        initial-buffer-choice t
        display-line-numbers-type 'relative
        dired-dwim-target t)

(menu-bar-mode -1)
(tool-bar-mode -1)
(scroll-bar-mode -1)
(fringe-mode 0)
(add-to-list 'default-frame-alist '(undecorated . t))
(winner-mode 1)
(column-number-mode 1)
(global-display-line-numbers-mode 1)
(fido-vertical-mode 1)
(set-face-attribute 'default nil :height 170)

;; Daemon starts with a short PATH; expose per-user tools and coding agents.
(let ((path (parse-colon-path (getenv "PATH"))))
  (dolist (dir '("~/.local/bin" "~/.opencode/bin"))
    (let ((d (directory-file-name (expand-file-name dir))))
      (add-to-list 'exec-path d)
      (unless (member (file-name-as-directory d) path)
        (setenv "PATH" (concat d path-separator (getenv "PATH")))))))

;; Compilation
(declare-function compilation-read-command "compile")
(declare-function compilation--ensure-parse "compile")
(declare-function compile-goto-error "compile")

(defun my/compile ()
  "Run `compile' with an empty initial prompt while preserving history."
  (interactive)
  (require 'compile)
  (compile (compilation-read-command "")))

(defun my/select-compilation-window (buf _status)
  "Select the window showing BUF when a compilation finishes."
  (when-let* ((win (get-buffer-window buf)))
    (select-window win)))

(defun my/compile-mouse-goto-error (event)
  "Jump to the compilation error on the clicked line, or move point."
  (interactive "e")
  (mouse-set-point event)
  (compilation--ensure-parse (point))
  (when (text-property-not-all (line-beginning-position) (line-end-position)
                               'compilation-message nil)
    (compile-goto-error event)))

(use-package compile
  :ensure nil
  :defer t
  :custom (compile-command "")
  :hook (compilation-filter . ansi-color-compilation-filter)
  :init
  (add-hook 'compilation-finish-functions #'my/select-compilation-window)
  (keymap-global-set "<remap> <compile>" #'my/compile)
  (add-to-list 'display-buffer-alist
               `(,(rx bos "*compilation*" eos)
                 (display-buffer-reuse-window display-buffer-at-bottom)
                 (window-height . 0.4)
                 (preserve-size . (nil . t))
                 (post-command-select-window . t)))
  :config
  (add-to-list 'compilation-error-regexp-alist-alist
               `(odin
                 ,(rx bol (group (+ (not (any ?\( ?\n))))
                      "(" (group (+ digit)) ":" (group (+ digit)) ")"
                      (? " " (or (group "Warning") (group (or "Hint" "Note"))) ":"))
                 1 2 3 (4 . 5)))
  (add-to-list 'compilation-error-regexp-alist 'odin))

;; Dired (keep Emacs bindings, plus Evil `:' and `/')
(use-package dired
  :ensure nil
  :bind (:map dired-mode-map
              ("_" . dired-create-empty-file)
              (":" . evil-ex)
              ("/" . evil-search-forward)))

;; Evil
(use-package evil
  :init
  (setq evil-want-C-u-scroll t
        evil-want-C-i-jump t
        evil-undo-system 'undo-redo)
  :custom (evil-insert-state-cursor 'box)
  :config
  (evil-mode 1)

  ;; Default `d' to the black-hole register unless an explicit register is given.
  (evil-define-operator my/evil-delete-blackhole (beg end type register yank-handler)
    "Delete text from BEG to END, defaulting to the black-hole register."
    (interactive "<R><x><y>")
    (evil-delete beg end type (or register ?_) yank-handler))

  (keymap-set evil-normal-state-map "d" #'my/evil-delete-blackhole)
  (keymap-set evil-visual-state-map "d" #'my/evil-delete-blackhole)
  (keymap-set evil-insert-state-map "C-v" #'yank)
  (keymap-set evil-insert-state-map "C-S-v" #'yank)
  (keymap-set evil-normal-state-map "C-S-v" #'evil-paste-after)

  (evil-ex-define-cmd "Man" #'man)
  (evil-ex-define-cmd "compile" #'my/compile)
  (evil-ex-define-cmd "recompile" #'recompile)
  (evil-set-initial-state 'Man-mode 'normal)
  (evil-set-initial-state 'compilation-mode 'normal)
  (evil-set-initial-state 'dired-mode 'emacs)

  (with-eval-after-load 'compile
    (evil-define-key 'normal compilation-mode-map
      (kbd "RET") #'compile-goto-error
      [mouse-1] #'my/compile-mouse-goto-error
      [mouse-2] #'compile-goto-error
      (kbd "gr") #'recompile
      (kbd "q") #'quit-window
      (kbd "TAB") #'compilation-next-error
      (kbd "<backtab>") #'compilation-previous-error)))

;; Theme (sanitize nil face colors in memory so Emacs 30+ stops warning per frame)
(use-package gruber-darker-theme
  :config
  (load-theme 'gruber-darker t)
  (letrec ((fix (lambda (x)
                  (while (consp x)
                    (when (and (memq (car x) '(:foreground :background))
                               (consp (cdr x)) (null (cadr x)))
                      (setcar (cdr x) 'unspecified))
                    (funcall fix (car x))
                    (setq x (cdr x))))))
    (let ((settings (copy-tree (get 'gruber-darker 'theme-settings))))
      (funcall fix settings)
      (put 'gruber-darker 'theme-settings settings)
      (disable-theme 'gruber-darker)
      (enable-theme 'gruber-darker))))

;; Tree-sitter & languages
(when (treesit-available-p)
  (add-to-list 'treesit-extra-load-path
               (expand-file-name "tree-sitter" my/emacs-cache-root)))

(defun my/gofmt-buffer ()
  "Format the current Go buffer with `gofmt', preserving point and mark."
  (interactive)
  (when (executable-find "gofmt")
    (let ((src (current-buffer)))
      (with-temp-buffer
        (let ((out (current-buffer)))
          (when (zerop (with-current-buffer src
                         (call-process-region (point-min) (point-max)
                                              "gofmt" nil (list out nil))))
            (with-current-buffer src
              (replace-region-contents (point-min) (point-max) out))))))))

(defun my/go-ts-setup ()
  (setq-local tab-width 4)
  (add-hook 'before-save-hook #'my/gofmt-buffer nil t))

(use-package go-ts-mode
  :ensure nil
  :defer t
  :custom (go-ts-indent-offset 4)
  :hook (go-ts-mode . my/go-ts-setup))

(use-package nix-mode
  :mode "\\.nix\\'")

(use-package odin-ts-mode
  :vc (:url "https://github.com/Sampie159/odin-ts-mode" :rev :newest)
  :when (treesit-available-p)
  :mode "\\.odin\\'"
  :init
  (with-eval-after-load 'treesit
    (add-to-list 'treesit-language-source-alist
                 '(odin "https://github.com/tree-sitter-grammars/tree-sitter-odin" "v1.3.0"))))

(defun my/c3-ts-setup ()
  (setq-local tab-width 4)
  (eglot-ensure))

(use-package c3-ts-mode
  :vc (:url "https://github.com/c3lang/c3-ts-mode" :rev :newest)
  :when (treesit-available-p)
  :mode "\\.c3[it]?\\'"
  :custom (c3-ts-mode-indent-offset 4)
  :hook (c3-ts-mode . my/c3-ts-setup)
  :init
  (with-eval-after-load 'treesit
    (add-to-list 'treesit-language-source-alist
                 '(c3 "https://github.com/c3lang/tree-sitter-c3" "v0.13.2")))
  (with-eval-after-load 'eglot
    (add-to-list 'eglot-server-programs '(c3-ts-mode . ("c3ls")))))

;; Tools
(use-package vterm
  :bind ("C-c t" . vterm)
  :custom (vterm-environment '("BLESH_AUTO_DISABLE=1")))

(use-package magit :defer t)

(use-package alcove
  :vc (:url "https://github.com/nottzaid/alcove" :rev :newest)
  :bind (("C-c o" . alcove)
         ("C-c h" . alcove-toggle)
         ("C-c r" . alcove-resume)))

(use-package envrc
  :hook (after-init . envrc-global-mode))

(load custom-file 'noerror 'nomessage)

;;; init.el ends here
