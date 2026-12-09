use super::inode::INode;
use crate::{
    memory::{AddressSpace, IovecIter, VirtAddr, VmFlags},
    posix::errno::{EResult, Errno},
    process::Identity,
    uapi,
    util::{
        event::Event,
        mutex::{Mutex, spin::SpinMutex},
    },
    vfs::{
        cache::{LookupFlags, PathNode},
        fs::anonfs,
        inode::{AccessFlags, Mode, NodeOps},
    },
};
use alloc::{sync::Arc, vec::Vec};
use core::{
    any::Any,
    fmt::Debug,
    num::NonZeroUsize,
    sync::atomic::{AtomicBool, Ordering},
};
use uapi::{fcntl::*, mman::*};

bitflags::bitflags! {
    #[derive(Debug, Clone, Copy)]
    pub struct OpenFlags: u32 {
        /// Create the file if it's missing.
        const Create = O_CREAT;
        /// Exclusive use.
        const Exclusive = O_EXCL;
        /// Do not assign a controlling terminal.
        const NoCtrlTerminal = O_NOCTTY;
        const Truncate = O_TRUNC;
        const Append = O_APPEND;
        const NonBlocking = O_NONBLOCK;
        const SyncData = O_DSYNC;
        /// Open this file as a directory.
        const Directory = O_DIRECTORY;
        /// Don't follow symbolic links.
        const NoFollow = O_NOFOLLOW;
        /// Close this file on a call to `execve`.
        const CloseOnExec = O_CLOEXEC;
        const Sync = O_SYNC;
        const SyncRead = O_RSYNC;
        const Direct = O_DIRECT;
        const LargeFile = O_LARGEFILE;
        /// Don't update the access time.
        const NoAccessTime = O_NOATIME;
        const Temporary = O_TMPFILE;
        const Read = O_RDONLY;
        const Write = O_WRONLY;
        const ReadWrite = O_RDWR;
        const Executable = O_EXEC;
    }

    #[derive(Debug, Clone, Copy)]
    pub struct MmapFlags: u32 {
        const Anonymous = MAP_ANONYMOUS;
        const Shared = MAP_SHARED;
        const Private = MAP_PRIVATE;
        const Fixed = MAP_FIXED;
    }
}

pub enum FilePosition {
    /// The file has no meaningful position.
    Stream,
    /// The file has a position, but reads or writes do not serialize the whole operation.
    Position(Mutex<u64>),
    /// Accesses through the shared file position are serialized.
    AtomicPosition(Mutex<u64>),
}

#[derive(Debug)]
pub enum SeekAnchor {
    /// Seek relative to the start of the file.
    Start(u64),
    /// Seek relative to the current cursor position.
    Current(i64),
    /// Seek relative to the end of the file.
    End(i64),
}

/// The kernel representation of an open file.
pub struct File {
    /// The cached entry for this file.
    pub path: Option<PathNode>,
    /// Absolute path resolved at open time.
    pub abs_path: Option<Vec<u8>>,
    /// Operations that can be performed on this file.
    pub ops: Arc<dyn FileOps>,
    /// The opened inode.
    pub inode: Arc<INode>,
    /// File open flags.
    pub flags: SpinMutex<OpenFlags>,
    pub position: FilePosition,
}

pub struct FileDescription {
    pub file: Arc<File>,
    pub close_on_exec: AtomicBool,
}

bitflags::bitflags! {
    #[derive(Debug, Clone, Copy, PartialEq, Eq)]
    pub struct PollFlags: i16 {
        const In = uapi::poll::POLLIN;
        const Out = uapi::poll::POLLOUT;
        const Pri = uapi::poll::POLLPRI;
        const Hup = uapi::poll::POLLHUP;
        const Err = uapi::poll::POLLERR;
        const Rdhup = uapi::poll::POLLRDHUP;
        const Nval = uapi::poll::POLLNVAL;
        const Rdnorm = uapi::poll::POLLRDNORM;
        const Rdband = uapi::poll::POLLRDBAND;
        const Wrnorm = uapi::poll::POLLWRNORM;
        const Wrband = uapi::poll::POLLWRBAND;

        const Read = uapi::poll::POLLIN | uapi::poll::POLLPRI | uapi::poll::POLLRDHUP | uapi::poll::POLLRDNORM | uapi::poll::POLLRDBAND;
        const Write = uapi::poll::POLLOUT | uapi::poll::POLLWRNORM | uapi::poll::POLLWRBAND;
    }
}

impl PollFlags {
    pub fn wants_read_wake(self) -> bool {
        self.intersects(Self::Read | Self::Err | Self::Hup) || !self.intersects(Self::Write)
    }

    pub fn wants_write_wake(self) -> bool {
        self.intersects(Self::Write | Self::Err | Self::Hup) || !self.intersects(Self::Read)
    }
}

pub struct PollEventSet<'a> {
    events: Vec<&'a Event>,
}

impl<'a> PollEventSet<'a> {
    pub fn new() -> Self {
        Self { events: Vec::new() }
    }

    pub fn one(event: &'a Event) -> Self {
        Self {
            events: Vec::from([event]),
        }
    }

    pub fn add(mut self, event: &'a Event) -> Self {
        if !self
            .events
            .iter()
            .any(|existing| core::ptr::eq(*existing, event))
        {
            self.events.push(event);
        }
        self
    }

    pub fn iter(self) -> impl Iterator<Item = &'a Event> {
        self.events.into_iter()
    }
}

impl FileDescription {
    pub fn new(file: Arc<File>) -> Self {
        Self {
            file,
            close_on_exec: AtomicBool::new(false),
        }
    }
}

impl Clone for FileDescription {
    fn clone(&self) -> Self {
        Self {
            file: self.file.clone(),
            close_on_exec: AtomicBool::new(self.close_on_exec.load(Ordering::Acquire)),
        }
    }
}

impl FileDescription {
    pub fn duplicate(&self, close_on_exec: bool) -> Self {
        Self {
            file: self.file.clone(),
            close_on_exec: AtomicBool::new(close_on_exec),
        }
    }
}

/// Operations that can be performed on a file. Every trait function has a
/// generic implementation, which treats it as unimplemented.
/// Inputs have been sanitized when these functions are called.
pub trait FileOps: Sync + Send + Any {
    /// Reads from the file into a buffer.
    /// Returns actual bytes read and the new offset.
    fn read(&self, file: &File, buffer: &mut IovecIter, offset: u64) -> EResult<isize> {
        let _ = (offset, buffer, file);
        Ok(0)
    }

    /// Writes a buffer to the file.
    /// Returns actual bytes written.
    fn write(&self, file: &File, buffer: &mut IovecIter, offset: u64) -> EResult<isize> {
        let _ = (offset, buffer, file);
        Err(Errno::EINVAL)
    }

    /// Performs a generic ioctl operation on the file.
    /// Returns a driver specific status code if it was successful.
    fn ioctl(&self, file: &File, request: usize, arg: VirtAddr) -> EResult<usize> {
        _ = (arg, request, file);
        Err(Errno::ENOTTY)
    }

    fn seekable(&self) -> bool {
        false
    }

    /// Polls this file with a mask.
    fn poll(&self, file: &File, mask: PollFlags) -> EResult<PollFlags> {
        _ = (file, mask);
        Ok(mask)
    }

    /// Returns the events that can change readiness for the requested poll mask.
    fn poll_events(&self, file: &File, mask: PollFlags) -> PollEventSet<'_> {
        let _ = (file, mask);
        PollEventSet::new()
    }

    /// Maps the file into an [`AddressSpace`].
    fn mmap(
        &self,
        file: &File,
        space: &mut AddressSpace,
        addr: VirtAddr,
        len: NonZeroUsize,
        prot: VmFlags,
        flags: MmapFlags,
        offset: uapi::off_t,
    ) -> EResult<VirtAddr> {
        let _ = (file, space, addr, len, prot, flags, offset);
        Err(Errno::ENODEV)
    }

    fn sync(&self, file: &File, data_only: bool) -> EResult<()> {
        let _ = (file, data_only);
        Ok(())
    }
}

impl File {
    fn position_for_inode(inode: &INode) -> FilePosition {
        match &inode.node_ops {
            NodeOps::Regular(_) | NodeOps::Directory(_) => {
                FilePosition::AtomicPosition(Mutex::new(0))
            }
            _ => FilePosition::Position(Mutex::new(0)),
        }
    }

    fn advance_offset(offset: &mut u64, amount: isize) -> EResult<()> {
        if amount > 0 {
            *offset = offset.checked_add(amount as u64).ok_or(Errno::EOVERFLOW)?;
        }
        Ok(())
    }

    fn sync_after_write(&self, written: isize) -> EResult<()> {
        if written <= 0 {
            return Ok(());
        }

        let flags = *self.flags.lock();
        if flags.contains(OpenFlags::Sync) {
            self.sync(false)?;
        } else if flags.contains(OpenFlags::SyncData) {
            self.sync(true)?;
        }

        Ok(())
    }

    /// Opens a file referenced by a path.
    pub fn open(
        root: PathNode,
        cwd: PathNode,
        path: &[u8],
        flags: OpenFlags,
        mode: Mode,
        identity: &Identity,
    ) -> EResult<Arc<Self>> {
        if flags.contains(OpenFlags::Directory)
            && flags.intersects(OpenFlags::Create | OpenFlags::Temporary)
        {
            return Err(Errno::EINVAL);
        }

        let mut lookup_flags = LookupFlags::empty();
        // If we don't want to create a file when opening, the lookup must succeed.
        // If we want to create a temporary unnamed file, `path` is the directory of the owning FS.
        // In that case the path also has to exist.
        if !flags.contains(OpenFlags::Create) || flags.contains(OpenFlags::Temporary) {
            lookup_flags |= LookupFlags::MustExist;
        }
        if flags.contains(OpenFlags::Create | OpenFlags::Exclusive) {
            lookup_flags |= LookupFlags::MustNotExist;
        }
        if !flags.contains(OpenFlags::NoFollow)
            && !flags.contains(OpenFlags::Create | OpenFlags::Exclusive)
        {
            lookup_flags |= LookupFlags::FollowSymlinks;
        }

        let file_path = PathNode::lookup(root.clone(), cwd, path, identity, lookup_flags)?;
        match file_path.entry.get_inode() {
            Some(x) => Self::do_open_inode(&root, file_path, &x, flags, identity, false),
            None => {
                // If the lookup was successful, we expect that the entry is positive.
                if !flags.contains(OpenFlags::Create) {
                    warn!("Tried opening a file without O_CREAT and backing inode, this is a bug!");
                    return Err(Errno::ENOENT);
                }

                let parent = file_path
                    .lookup_parent()
                    .and_then(|p| p.entry.get_inode().ok_or(Errno::ENOENT))
                    .expect("Entry should always have a parent");

                parent.try_access(identity, AccessFlags::Write | AccessFlags::Exec, false)?;

                match &parent.node_ops {
                    NodeOps::Directory(x) => {
                        x.create(&parent, file_path.entry.clone(), mode, identity)?;
                        file_path
                            .lookup_parent()?
                            .entry
                            .children
                            .lock()
                            .insert(file_path.entry.name.clone(), file_path.entry.clone())
                    }
                    _ => return Err(Errno::ENOTDIR),
                };

                let file_node = file_path.entry.get_inode().unwrap();
                Self::do_open_inode(&root, file_path, &file_node, flags, identity, true)
            }
        }
    }

    pub fn open_with_anon_inode(
        inode: Arc<INode>,
        ops: Arc<dyn FileOps>,
        flags: OpenFlags,
    ) -> EResult<Arc<File>> {
        let file = File {
            path: None,
            abs_path: None,
            ops,
            inode,
            flags: SpinMutex::new(flags),
            position: FilePosition::Stream,
        };

        Ok(Arc::try_new(file)?)
    }

    pub fn open_anonymous(
        ops: Arc<dyn FileOps>,
        flags: OpenFlags,
        identity: &Identity,
    ) -> EResult<Arc<File>> {
        let inode = anonfs::create_anon_inode(
            NodeOps::Anonymous(ops.clone()),
            Mode::from_bits_truncate(0o600),
            identity,
        )?;
        Self::open_with_anon_inode(inode, ops, flags)
    }

    fn open_access(flags: OpenFlags) -> AccessFlags {
        if flags.contains(OpenFlags::Executable) {
            return AccessFlags::empty();
        }

        let mut access = AccessFlags::empty();
        if flags.contains(OpenFlags::Read) {
            access |= AccessFlags::Read;
        }
        if flags.intersects(OpenFlags::Write | OpenFlags::Truncate) {
            access |= AccessFlags::Write;
        }
        access
    }

    fn do_open_inode(
        root: &PathNode,
        file_path: PathNode,
        inode: &Arc<INode>,
        flags: OpenFlags,
        identity: &Identity,
        created: bool,
    ) -> EResult<Arc<Self>> {
        // If we want to open as a directory, make sure this is actually a directory.
        if flags.contains(OpenFlags::Directory) {
            match &inode.node_ops {
                NodeOps::Directory(_) => {}
                _ => return Err(Errno::ENOTDIR),
            }
        }

        if matches!(&inode.node_ops, NodeOps::Directory(_))
            && flags.intersects(OpenFlags::Write | OpenFlags::Create | OpenFlags::Truncate)
        {
            return Err(Errno::EISDIR);
        }

        if !created {
            inode.try_access(identity, Self::open_access(flags), false)?;
        }

        let file = match &inode.node_ops {
            NodeOps::Regular(x) => {
                if flags.contains(OpenFlags::Truncate) {
                    if !flags.contains(OpenFlags::Write) {
                        return Err(Errno::EINVAL);
                    }
                    x.truncate(inode, 0)?;
                }

                let abs_path = file_path.absolute_path(root).ok();
                let result = File {
                    path: Some(file_path),
                    abs_path,
                    ops: x.clone(),
                    inode: inode.clone(),
                    flags: SpinMutex::new(flags),
                    position: Self::position_for_inode(inode),
                };
                Arc::try_new(result)?
            }
            NodeOps::Directory(dir) => dir.open(inode, file_path, flags, identity)?,
            NodeOps::BlockDevice(x) => {
                // Capture the absolute path now, while the opening namespace is still reachable.
                let abs_path = file_path.absolute_path(root).ok();
                let result = File {
                    path: Some(file_path),
                    abs_path,
                    ops: x.clone().open(flags)?,
                    inode: inode.clone(),
                    flags: SpinMutex::new(flags),
                    position: Self::position_for_inode(inode),
                };
                Arc::try_new(result)?
            }
            NodeOps::CharacterDevice(x) => {
                // Capture the absolute path now, while the opening namespace is still reachable.
                let abs_path = file_path.absolute_path(root).ok();
                let result = File {
                    path: Some(file_path),
                    abs_path,
                    ops: x.clone().open(flags)?,
                    inode: inode.clone(),
                    flags: SpinMutex::new(flags),
                    position: Self::position_for_inode(inode),
                };
                Arc::try_new(result)?
            }
            NodeOps::FIFO(pipe) => {
                let ops = pipe.open_fifo(flags)?;
                let result = File {
                    path: Some(file_path),
                    abs_path: None,
                    ops,
                    inode: inode.clone(),
                    flags: SpinMutex::new(flags),
                    position: FilePosition::Stream,
                };
                Arc::try_new(result)?
            }
            NodeOps::SymbolicLink(_) => return Err(Errno::ELOOP),
            // Doesn't make sense to call open() on anything else.
            _ => return Err(Errno::ENOTSUP),
        };

        Ok(file)
    }

    /// Reads into a buffer from a file.
    /// Returns actual bytes read.
    pub fn read(&self, buf: &mut IovecIter) -> EResult<isize> {
        if buf.is_empty() {
            return Ok(0);
        }

        match &self.position {
            FilePosition::Stream => self.ops.read(self, buf, 0),
            FilePosition::AtomicPosition(offset) => {
                let mut offset = offset.lock();
                let read = self.ops.read(self, buf, *offset)?;
                Self::advance_offset(&mut offset, read)?;
                Ok(read)
            }
            FilePosition::Position(offset) => {
                let mut pos = *offset.lock();
                let read = self.ops.read(self, buf, pos)?;
                Self::advance_offset(&mut pos, read)?;
                *offset.lock() = pos;
                Ok(read)
            }
        }
    }

    /// Reads into a buffer from a file at a specified offset.
    /// Returns actual bytes read.
    pub fn pread(&self, buf: &mut IovecIter, offset: u64) -> EResult<isize> {
        if buf.is_empty() {
            return Ok(0);
        }
        if matches!(&self.position, FilePosition::Stream) {
            return Err(Errno::ESPIPE);
        }

        self.ops.read(self, buf, offset)
    }

    pub fn pread_kernel(&self, buf: &mut [u8], offset: u64) -> EResult<isize> {
        let iovecs = [unsafe { IovecIter::iovec_from_mut_ptr(buf) }];
        let mut iter = unsafe { IovecIter::new_kernel(&iovecs) };
        self.pread(&mut iter, offset)
    }

    /// Writes a buffer to a file.
    /// Returns actual bytes written.
    pub fn write(&self, buf: &mut IovecIter) -> EResult<isize> {
        if buf.is_empty() {
            return Ok(0);
        }

        let append = self.flags.lock().contains(OpenFlags::Append);
        let _append_guard = append.then(|| self.inode.append_lock.lock());

        let written = match &self.position {
            FilePosition::Stream => self.ops.write(self, buf, 0),
            FilePosition::AtomicPosition(offset) => {
                let mut offset = offset.lock();
                if append {
                    *offset = self.inode.len() as u64;
                }
                let written = self.ops.write(self, buf, *offset)?;
                Self::advance_offset(&mut offset, written)?;
                Ok(written)
            }
            FilePosition::Position(offset) => {
                let mut pos = *offset.lock();
                if append {
                    pos = self.inode.len() as u64;
                }
                let written = self.ops.write(self, buf, pos)?;
                Self::advance_offset(&mut pos, written)?;
                *offset.lock() = pos;
                Ok(written)
            }
        }?;

        Self::check_progress(written)?;
        self.sync_after_write(written)?;
        Ok(written)
    }

    fn check_progress(written: isize) -> EResult<()> {
        if written == 0 {
            warn!("write reported zero progress for a non-empty buffer");
            return Err(Errno::EIO);
        }
        Ok(())
    }

    /// Writes a buffer to a file at a specified offset.
    /// Returns actual bytes written.
    pub fn pwrite(&self, buf: &mut IovecIter, offset: u64) -> EResult<isize> {
        if buf.is_empty() {
            return Ok(0);
        }
        if matches!(&self.position, FilePosition::Stream) {
            return Err(Errno::ESPIPE);
        }

        let written = self.ops.write(self, buf, offset)?;
        Self::check_progress(written)?;
        self.sync_after_write(written)?;
        Ok(written)
    }

    pub fn pwrite_kernel(&self, buf: &[u8], offset: u64) -> EResult<isize> {
        let iovecs = [unsafe { IovecIter::iovec_from_ptr(buf) }];
        let mut iter = unsafe { IovecIter::new_kernel(&iovecs) };
        self.pwrite(&mut iter, offset)
    }

    pub fn poll(&self, mask: PollFlags) -> EResult<PollFlags> {
        self.ops.poll(self, mask)
    }

    pub fn sync(&self, data_only: bool) -> EResult<()> {
        self.ops.sync(self, data_only)
    }

    pub fn flush_on_close(&self) -> EResult<()> {
        let flags = *self.flags.lock();
        if flags.intersects(OpenFlags::Write | OpenFlags::ReadWrite) {
            self.sync(false)?;
        }
        Ok(())
    }

    pub fn tell(&self) -> u64 {
        match &self.position {
            FilePosition::Stream => 0,
            FilePosition::Position(position) | FilePosition::AtomicPosition(position) => {
                *position.lock()
            }
        }
    }

    pub fn seek(&self, offset: SeekAnchor) -> EResult<u64> {
        match self.inode.node_ops {
            NodeOps::CharacterDevice(_) if self.ops.seekable() => {
                return match offset {
                    SeekAnchor::Start(x) => Ok(x),
                    SeekAnchor::Current(x) | SeekAnchor::End(x) => Ok(x.max(0) as u64),
                };
            }
            NodeOps::CharacterDevice(_)
            | NodeOps::Socket(_)
            | NodeOps::FIFO(_)
            | NodeOps::Anonymous(_) => {
                return Err(Errno::ESPIPE);
            }
            _ => (),
        }

        let mut position = match &self.position {
            FilePosition::Stream => return Err(Errno::ESPIPE),
            FilePosition::Position(position) | FilePosition::AtomicPosition(position) => {
                position.lock()
            }
        };

        match offset {
            SeekAnchor::Start(x) => {
                *position = x;
                Ok(x)
            }
            SeekAnchor::Current(x) => {
                let new = position.checked_add_signed(x).ok_or(Errno::EOVERFLOW)?;
                *position = new;
                Ok(new)
            }
            SeekAnchor::End(x) => {
                let size = self.inode.size.lock();

                let new = if x.is_negative() {
                    size.checked_add_signed(x as _).ok_or(Errno::EINVAL)?
                } else {
                    size.checked_add_signed(x as _).ok_or(Errno::EOVERFLOW)?
                };

                *position = new as _;
                Ok(new as _)
            }
        }
    }

    pub fn mmap(
        &self,
        space: &mut AddressSpace,
        addr: VirtAddr,
        len: NonZeroUsize,
        prot: VmFlags,
        flags: MmapFlags,
        offset: uapi::off_t,
    ) -> EResult<VirtAddr> {
        self.ops.mmap(self, space, addr, len, prot, flags, offset)
    }

    pub fn ioctl(&self, request: usize, arg: VirtAddr) -> EResult<usize> {
        self.ops.ioctl(self, request, arg)
    }
}
