use super::fs::{MountFlags, SuperBlock};
use crate::{
    device::{Device, block::BlockDevice, net::Socket},
    posix::errno::{EResult, Errno},
    process::Identity,
    uapi::{
        self,
        access::{R_OK, W_OK, X_OK},
        dirent::dirent,
        off_t,
        stat::*,
        time::timespec,
    },
    util::mutex::{Mutex, spin::SpinMutex},
    vfs::{
        Entry, PathNode,
        file::{File, FileOps, OpenFlags},
        pipe::PipeBuffer,
    },
};
use alloc::sync::Arc;
use core::{any::Any, fmt::Debug};

/// A standalone file system node, also commonly referred to as a vnode.
/// It is used to represent a file or sized memory in a generic way.
pub struct INode {
    /// Operations that only work on a certain type of node.
    pub node_ops: NodeOps,
    /// The super block which this node is located in.
    pub sb: Option<Arc<dyn SuperBlock>>,

    // The following fields make up `stat`.
    pub id: usize,
    pub size: SpinMutex<usize>,
    pub uid: SpinMutex<uapi::uid_t>,
    pub gid: SpinMutex<uapi::gid_t>,
    pub atime: SpinMutex<timespec>,
    pub mtime: SpinMutex<timespec>,
    pub ctime: SpinMutex<timespec>,
    pub mode: SpinMutex<Mode>,

    pub append_lock: Mutex<()>,
}

impl INode {
    pub fn new(ops: NodeOps, super_block: Option<Arc<dyn SuperBlock>>) -> Self {
        Self {
            node_ops: ops,
            sb: super_block,
            id: 0,
            size: SpinMutex::new(0),
            uid: SpinMutex::new(0),
            gid: SpinMutex::new(0),
            atime: SpinMutex::new(timespec::default()),
            mtime: SpinMutex::new(timespec::default()),
            ctime: SpinMutex::new(timespec::default()),
            mode: SpinMutex::new(Mode::empty()),
            append_lock: Mutex::new(()),
        }
    }

    /// Checks if the node can be accessed with the given identity.
    /// Returns [`Errno::EACCES`] if an access is not allowed.
    pub fn try_access(&self, ident: &Identity, access: AccessFlags, use_real: bool) -> EResult<()> {
        let mount_flags = self.mount_flags();
        let is_regular = matches!(self.node_ops, NodeOps::Regular(_));
        let is_directory = matches!(self.node_ops, NodeOps::Directory(_));
        let is_symlink = matches!(self.node_ops, NodeOps::SymbolicLink(_));

        if access.contains(AccessFlags::Write)
            && mount_flags.contains(MountFlags::ReadOnly)
            && (is_regular || is_directory || is_symlink)
        {
            return Err(Errno::EROFS);
        }
        if access.contains(AccessFlags::Exec)
            && mount_flags.contains(MountFlags::NoExec)
            && is_regular
        {
            return Err(Errno::EACCES);
        }

        let mode = self.mode.lock().clone();
        if ident.is_root(use_real) {
            // If this file is not able to be executed, always fail.
            let any_exec = mode.intersects(Mode::UserExec | Mode::GroupExec | Mode::OtherExec);
            if access.contains(AccessFlags::Exec) && !is_directory && !any_exec {
                return Err(Errno::EACCES);
            }

            return Ok(());
        }

        if !self.granted_access(ident, &mode, use_real).contains(access) {
            return Err(Errno::EACCES);
        }

        Ok(())
    }

    fn granted_access(&self, ident: &Identity, mode: &Mode, use_real: bool) -> AccessFlags {
        let uid = match use_real {
            true => ident.user_id,
            false => ident.effective_user_id,
        };

        let (read, write, exec) = if uid == *self.uid.lock() {
            (Mode::UserRead, Mode::UserWrite, Mode::UserExec)
        } else if ident.in_group(*self.gid.lock(), use_real) {
            (Mode::GroupRead, Mode::GroupWrite, Mode::GroupExec)
        } else {
            (Mode::OtherRead, Mode::OtherWrite, Mode::OtherExec)
        };

        let mut granted = AccessFlags::empty();
        granted.set(AccessFlags::Read, mode.contains(read));
        granted.set(AccessFlags::Write, mode.contains(write));
        granted.set(AccessFlags::Exec, mode.contains(exec));
        granted
    }

    pub fn check_sticky(&self, victim: &INode, ident: &Identity) -> EResult<()> {
        if ident.is_effective_superuser() || !self.mode.lock().contains(Mode::Sticky) {
            return Ok(());
        }

        let euid = ident.effective_user_id;
        if euid != *victim.uid.lock() && euid != *self.uid.lock() {
            return Err(Errno::EPERM);
        }

        Ok(())
    }

    pub fn check_exec(&self, ident: &Identity) -> EResult<()> {
        if !matches!(self.node_ops, NodeOps::Regular(_)) {
            return Err(Errno::EACCES);
        }
        self.try_access(ident, AccessFlags::Exec, false)
    }

    pub fn len(&self) -> usize {
        *self.size.lock()
    }

    /// Updates the node with given timestamps.
    /// If an argument is [`None`], the respective value is not updated.
    pub fn update_time(
        &self,
        mtime: Option<timespec>,
        atime: Option<timespec>,
        ctime: Option<timespec>,
    ) {
        if let Some(mtime) = mtime {
            *self.mtime.lock() = mtime;
        }
        if let Some(atime) = atime {
            *self.atime.lock() = atime;
        }
        if let Some(ctime) = ctime {
            *self.ctime.lock() = ctime;
        }
    }

    fn mount_flags(&self) -> MountFlags {
        self.sb
            .as_ref()
            .map_or(MountFlags::empty(), |sb| sb.flags())
    }

    fn is_owner(&self, ident: &Identity) -> bool {
        ident.is_effective_superuser() || ident.effective_user_id == *self.uid.lock()
    }

    /// Changes permissions on this `node`.
    pub fn chmod(&self, mut mode: Mode, ident: &Identity) -> EResult<()> {
        if self.mount_flags().contains(MountFlags::ReadOnly) {
            return Err(Errno::EROFS);
        }
        if !self.is_owner(ident) {
            return Err(Errno::EPERM);
        }

        if !ident.is_effective_superuser()
            && matches!(self.node_ops, NodeOps::Regular(_))
            && !ident.in_group(*self.gid.lock(), false)
        {
            mode.remove(Mode::SetGroupId);
        }

        *self.mode.lock() = mode;
        *self.ctime.lock() = timespec::now();
        Ok(())
    }

    /// Changes ownership on this `node`.
    pub fn chown(
        &self,
        uid: Option<uapi::uid_t>,
        gid: Option<uapi::gid_t>,
        ident: &Identity,
    ) -> EResult<()> {
        if self.mount_flags().contains(MountFlags::ReadOnly) {
            return Err(Errno::EROFS);
        }

        if !ident.is_effective_superuser() {
            let owner = *self.uid.lock();
            let group = *self.gid.lock();
            let uid_ok = uid.is_none_or(|uid| uid == owner);
            let gid_ok = gid.is_none_or(|gid| gid == group || ident.in_group(gid, false));
            if ident.effective_user_id != owner || !uid_ok || !gid_ok {
                return Err(Errno::EPERM);
            }
        }

        if uid.is_none() && gid.is_none() {
            return Ok(());
        }

        if let Some(uid) = uid {
            *self.uid.lock() = uid;
        }
        if let Some(gid) = gid {
            *self.gid.lock() = gid;
        }

        let mut mode = self.mode.lock();
        if !ident.is_effective_superuser()
            && matches!(self.node_ops, NodeOps::Regular(_))
            && mode.intersects(Mode::UserExec | Mode::GroupExec | Mode::OtherExec)
        {
            mode.remove(Mode::SetUserId | Mode::SetGroupId);
        }
        drop(mode);

        *self.ctime.lock() = timespec::now();
        Ok(())
    }

    /// Changes the access and modification times of this `node`.
    /// If `times` is [`None`], both are set to the current time.
    pub fn utimens(&self, times: Option<[timespec; 2]>, ident: &Identity) -> EResult<()> {
        let now = timespec::now();
        let times = times.unwrap_or(
            [timespec {
                tv_sec: 0,
                tv_nsec: UTIME_NOW,
            }; 2],
        );

        let is_valid = |t: &timespec| {
            matches!(t.tv_nsec, UTIME_NOW | UTIME_OMIT) || (0..1_000_000_000).contains(&t.tv_nsec)
        };
        if !times.iter().all(is_valid) {
            return Err(Errno::EINVAL);
        }
        if times.iter().all(|t| t.tv_nsec == UTIME_OMIT) {
            return Ok(());
        }
        if self.mount_flags().contains(MountFlags::ReadOnly) {
            return Err(Errno::EROFS);
        }

        if !self.is_owner(ident) {
            let only_now = times
                .iter()
                .all(|t| matches!(t.tv_nsec, UTIME_NOW | UTIME_OMIT));
            if !only_now {
                return Err(Errno::EPERM);
            }
            self.try_access(ident, AccessFlags::Write, false)?;
        }

        let resolve = |t: timespec| match t.tv_nsec {
            UTIME_OMIT => None,
            UTIME_NOW => Some(now),
            _ => Some(t),
        };
        self.update_time(resolve(times[1]), resolve(times[0]), Some(now));
        Ok(())
    }

    pub fn file_ops(&self) -> Arc<dyn FileOps> {
        match &self.node_ops {
            NodeOps::Regular(x) => x.clone(),
            NodeOps::Directory(x) => x.clone(),
            NodeOps::SymbolicLink(x) => x.clone(),
            NodeOps::FIFO(_) => {
                unreachable!("FIFOs must be opened through PipeBuffer::open_fifo")
            }
            NodeOps::BlockDevice(_) | NodeOps::CharacterDevice(_) => {
                unreachable!("Devices must be opened through device::Device")
            }
            NodeOps::Socket(s) => s.clone(),
            NodeOps::Anonymous(x) => x.clone(),
        }
    }
}

/// Operations which work on any kind of [`INode`].
pub trait CommonOps: Debug {
    /// Synchronizes the node metadata back to the underlying file system.
    fn sync(&self, node: &INode) -> EResult<()>;
}

pub enum NodeOps {
    Regular(Arc<dyn RegularOps>),
    Directory(Arc<dyn DirectoryOps>),
    SymbolicLink(Arc<dyn SymlinkOps>),
    FIFO(Arc<PipeBuffer>),
    BlockDevice(Arc<dyn BlockDevice>),
    CharacterDevice(Arc<dyn Device>),
    Socket(Arc<Socket>),
    /// A file which no file system can produce.
    Anonymous(Arc<dyn FileOps>),
}

pub enum MknodTarget {
    BlockDevice(Arc<dyn BlockDevice>),
    CharacterDevice(Arc<dyn Device>),
    Socket(Arc<Socket>),
    Fifo,
}

/// Operations for directory [`INode`]s.
pub trait DirectoryOps: FileOps + Any {
    /// Looks up all children in an `node` directory and caches them in `entry`.
    /// An implementation shall return [`Errno::ENOENT`] if a lookup fails and
    /// shall leave `entry` unchanged.
    fn lookup(&self, self_node: &Arc<INode>, entry: &PathNode) -> EResult<()>;

    /// Opens a directory.
    fn open(
        &self,
        self_node: &Arc<INode>,
        entry: PathNode,
        flags: OpenFlags,
        identity: &Identity,
    ) -> EResult<Arc<File>>;

    /// Creates a new regular file. The implementation should create the [`INode`]
    /// and set it in the given `entry`.
    fn create(
        &self,
        self_node: &Arc<INode>,
        entry: Arc<Entry>,
        mode: Mode,
        identity: &Identity,
    ) -> EResult<()> {
        let _ = (self_node, entry, mode, identity);
        Err(Errno::EPERM)
    }

    /// Creates a new regular file. The implementation should create the [`INode`]
    /// and set it in the given `path.entry`.
    fn mkdir(
        &self,
        self_node: &Arc<INode>,
        path: PathNode,
        mode: Mode,
        identity: &Identity,
    ) -> EResult<()> {
        let _ = (self_node, path, mode, identity);
        Err(Errno::EPERM)
    }

    /// Creates a new symbolic link.
    fn symlink(
        &self,
        self_node: &Arc<INode>,
        path: PathNode,
        target_path: &[u8],
        identity: &Identity,
    ) -> EResult<()> {
        let _ = (self_node, path, target_path, identity);
        Err(Errno::EPERM)
    }

    /// Creates a new hard link.
    fn link(
        &self,
        self_node: &Arc<INode>,
        path: &PathNode,
        target: &Arc<INode>,
        identity: &Identity,
    ) -> EResult<()>;

    /// Removes a link.
    fn unlink(&self, self_node: &Arc<INode>, path: &PathNode, identity: &Identity) -> EResult<()>;

    /// Removes an empty child directory referenced by `path`.
    /// The caller guarantees the directory is empty before invoking this.
    /// Unlike [`DirectoryOps::unlink`], an implementation must account for the directory's `..` entry
    /// on the parent's link count and free the directory's own inode.
    fn rmdir(&self, self_node: &Arc<INode>, path: &PathNode, identity: &Identity) -> EResult<()> {
        self.unlink(self_node, path, identity)
    }

    /// Renames a node.
    fn rename(
        &self,
        self_node: &Arc<INode>,
        path: PathNode,
        target: &Arc<INode>,
        target_path: PathNode,
        identity: &Identity,
    ) -> EResult<()>;

    fn mknod(
        &self,
        self_node: &Arc<INode>,
        mode: Mode,
        dev: Option<MknodTarget>,
        identity: &Identity,
    ) -> EResult<Arc<INode>> {
        let _ = (self_node, mode, dev, identity);
        Err(Errno::ENODEV)
    }

    /// Read directory entries into a buffer.
    /// Default implementation uses namecache.
    fn get_dir_entries(
        &self,
        self_node: &Arc<INode>,
        entry: Arc<Entry>,
        offset: off_t,
        buffer: &mut [dirent],
        identity: &Identity,
    ) -> EResult<usize> {
        let _ = (self_node, identity);
        let children = entry.children.lock();

        let mut read = 0;
        let mut current = 0;

        for child in children.values() {
            let inode = match child.get_inode() {
                Some(x) => x,
                None => continue,
            };

            if current < offset {
                current += 1;
                continue;
            }

            if read == buffer.len() {
                break;
            }

            buffer[read] = dirent {
                d_ino: inode.id,
                d_off: (current) as _,
                d_reclen: size_of::<dirent>() as _,
                d_type: match inode.node_ops {
                    NodeOps::Regular(_) => uapi::dirent::DT_REG,
                    NodeOps::Directory(_) => uapi::dirent::DT_DIR,
                    NodeOps::SymbolicLink(_) => uapi::dirent::DT_LNK,
                    NodeOps::FIFO(_) => uapi::dirent::DT_FIFO,
                    NodeOps::BlockDevice(_) => uapi::dirent::DT_BLK,
                    NodeOps::CharacterDevice(_) => uapi::dirent::DT_CHR,
                    NodeOps::Socket(_) => uapi::dirent::DT_SOCK,
                    // Never reachable: anonymous nodes have no directory entry.
                    NodeOps::Anonymous(_) => uapi::dirent::DT_UNKNOWN,
                },
                d_name: [0u8; _],
            };

            buffer[read].d_name[..child.name.len()].copy_from_slice(&child.name);

            read += 1;
            current += 1;
        }

        Ok(read)
    }
}

/// Operations for regular file [`INode`]s.
pub trait RegularOps: FileOps + Any {
    /// Truncates the node to a given new_length in bytes.
    /// `new_length` must be equal or less than the current node size.
    fn truncate(&self, node: &INode, new_length: u64) -> EResult<()>;
}

/// Operations for symbolic link [`INode`]s.
pub trait SymlinkOps: FileOps + Any {
    /// Reads the path of the symbolic link of the node.
    /// Returns amount of bytes read into the buffer.
    fn read_link(&self, node: &INode, buf: &mut [u8]) -> EResult<u64>;
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub enum NodeType {
    Regular = S_IFREG as _,
    Directory = S_IFDIR as _,
    SymbolicLink = S_IFLNK as _,
    FIFO = S_IFIFO as _,
    BlockDevice = S_IFBLK as _,
    CharacterDevice = S_IFCHR as _,
    Socket = S_IFSOCK as _,
}

bitflags::bitflags! {
    #[derive(Debug, Clone, Copy)]
    pub struct AccessFlags: u32 {
        const Read = R_OK;
        const Write = W_OK;
        const Exec = X_OK;
    }

    #[derive(Debug, Default, Clone)]
    pub struct Mode: u32 {
        const UserRead = S_IRUSR;
        const UserWrite = S_IWUSR;
        const UserExec = S_IXUSR;

        const GroupRead = S_IRGRP;
        const GroupWrite = S_IWGRP;
        const GroupExec = S_IXGRP;

        const OtherRead = S_IROTH;
        const OtherWrite = S_IWOTH;
        const OtherExec = S_IXOTH;

        const SetUserId = S_ISUID;
        const SetGroupId = S_ISGID;

        const Sticky = S_ISVTX;
    }
}
