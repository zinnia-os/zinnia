use crate::{
    posix::errno::{EResult, Errno},
    process::{Process, task::Task},
    uapi::limits::PATH_MAX,
    vfs::{File, exec::ExecFormat, file::OpenFlags, inode::Mode},
};
use alloc::{sync::Arc, vec::Vec};

const SHEBANG_MAX_DEPTH: usize = 4;

#[derive(Debug)]
struct ShebangFormat;

impl ExecFormat for ShebangFormat {
    fn name(&self) -> &str {
        "shebang"
    }

    fn identify(&self, file: &File) -> bool {
        let mut buffer = [0u8; 2];
        match file.pread_kernel(&mut buffer, 0) {
            Ok(x) => {
                if x != buffer.len() as _ {
                    return false;
                }
            }
            Err(_) => return false,
        }

        buffer == *b"#!"
    }

    fn load(&self, proc: &Arc<Process>, info: &mut super::ExecInfo) -> EResult<Task> {
        if info.depth >= SHEBANG_MAX_DEPTH {
            return Err(Errno::ELOOP);
        }
        info.depth += 1;

        let mut interp = vec![0u8; PATH_MAX];
        let len = info.executable.pread_kernel(&mut interp, 2)? as usize; // Skip the #!
        interp.truncate(len);
        if let Some(end) = interp.iter().position(|&c| c == b'\n' || c == 0) {
            interp.truncate(end);
        }

        // Parse the shebang command line.
        let mut args = interp
            .split(|&x| x == b' ')
            .filter(|x| !x.is_empty()) // Skip whitespace.
            .map(|x| x.to_vec())
            .collect::<Vec<_>>();

        let mut script_args = if info.argv.is_empty() {
            Vec::new()
        } else {
            info.argv.split_off(1)
        };
        args.push(info.exec_path.clone());
        args.append(&mut script_args);

        info.argv = args;

        let interp_path = info.argv.first().ok_or(Errno::EINVAL)?;
        {
            let root = proc.root_dir.lock();
            let cwd = proc.working_dir.lock();
            let identity = proc.identity.lock();
            info.executable = File::open(
                root.clone(),
                cwd.clone(),
                interp_path,
                OpenFlags::Read | OpenFlags::Executable,
                Mode::empty(),
                &identity,
            )?;
            info.executable.inode.check_exec(&identity)?;
        }

        let format = super::identify(&info.executable).ok_or(Errno::ENOEXEC)?;
        format.load(proc, info)
    }
}

#[task(
    name = "generic.vfs.exec-shebang",
    depends = [crate::memory::MEMORY_STAGE],
    entails = [crate::vfs::VFS_STAGE],
)]
fn SHEBANG_STAGE() {
    super::register(&ShebangFormat);
}
